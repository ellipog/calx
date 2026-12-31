/* Intel oneVPL is an optional build input. A build without the SDK must never claim that the
 * dispatcher by itself is a usable encoder. */
#include "encode.h"

#if __has_include(<vpl/mfxvideo.h>) && __has_include(<vpl/mfxdispatcher.h>)
#include <vpl/mfxdispatcher.h>
#include <vpl/mfxvideo.h>
/* The ones it's compiled with here. Older ones lack some of the names. */
#if MFX_VERSION_MAJOR == 2 && MFX_VERSION_MINOR >= 15
#define HAS_VPL 1
#endif
#endif

#ifdef HAS_VPL
/* One outstanding asynchronous operation. Other input surfaces stay in encode.c's bounded queue.
 * GetNativeHandle lets the application's copy go straight to an encoder surface, including when
 * its allocation is taller than the visible picture. No pixel mapping or second copy is needed. */
#define FUNCTIONS(X) \
    X(MFXLoad) X(MFXUnload) X(MFXEnumImplementations) X(MFXDispReleaseImplDescription) \
    X(MFXCreateSession) X(MFXClose) X(MFXVideoCORE_SetHandle) X(MFXVideoCORE_SyncOperation) \
    X(MFXVideoENCODE_Query) X(MFXVideoENCODE_Init) X(MFXVideoENCODE_GetVideoParam) \
    X(MFXVideoENCODE_Close) X(MFXMemory_GetSurfaceForEncode) X(MFXVideoENCODE_EncodeFrameAsync)

typedef struct Vpl {
#define FIELD(name) __typeof__(&name) name;
    FUNCTIONS(FIELD)
#undef FIELD
    mfxLoader loader;
    mfxSession session;
    int initialized;
    mfxFrameSurface1* input[ENC_MOST_SLOTS];
    mfxBitstream bits;
    mfxSyncPoint pending;
    uint64_t version;
} Vpl;

/* Warnings aren't success here. In particular, partial acceleration is not a hardware encoder. */
static HRESULT status(mfxStatus s) {
    if (s == MFX_ERR_NONE) return S_OK;
    if (s == MFX_ERR_DEVICE_LOST || s == MFX_ERR_DEVICE_FAILED || s == MFX_ERR_GPU_HANG) return DXGI_ERROR_DEVICE_REMOVED;
    if (s == MFX_ERR_UNSUPPORTED || s == MFX_WRN_PARTIAL_ACCELERATION) return ENC_NO_ENCODER;
    if (s == MFX_WRN_INCOMPATIBLE_VIDEO_PARAM) return ENC_CHANGED;
    if (s == MFX_ERR_MEMORY_ALLOC) return E_OUTOFMEMORY;
    return (HRESULT)(0xa0e30000u | ((uint32_t)s & 0xffff));
}

static HRESULT functions(Enc* e, Vpl* v) {
#define GET(name) v->name = (__typeof__(v->name))GetProcAddress(e->dll, #name); if (!v->name) return ENC_NO_LIBRARY;
    FUNCTIONS(GET)
#undef GET
    return S_OK;
}

static HRESULT vpl_load(Enc* e, uint64_t* version) {
    Vpl v = {0};
    return functions(e, &v);
}

static void release_input(Vpl* v, uint32_t at) {
    mfxFrameSurface1* surface = v->input[at];
    if (surface) surface->FrameInterface->Release(surface);
    v->input[at] = NULL;
}

static void finish(Vpl* v) {
    for (uint32_t i = 0; i < ENC_MOST_SLOTS; i++) release_input(v, i);
    if (v->initialized) v->MFXVideoENCODE_Close(v->session);
    if (v->session) v->MFXClose(v->session);
    if (v->loader) v->MFXUnload(v->loader);
    wm_free(v->bits.Data);
}

static HRESULT start(Enc* e, Vpl* v) {
    HRESULT hr = functions(e, v);
    if (FAILED(hr)) return hr;
    v->loader = v->MFXLoad();
    if (!v->loader) return ENC_NO_LIBRARY;
    for (mfxU32 i = 0;; i++) {
        mfxHDL handle = NULL;
        mfxStatus s = v->MFXEnumImplementations(v->loader, i, MFX_IMPLCAPS_IMPLDESCSTRUCTURE, &handle);
        if (s == MFX_ERR_NOT_FOUND) return ENC_NO_ENCODER;
        if (s != MFX_ERR_NONE) return status(s);
        mfxImplDescription* desc = handle;
        int hardware = desc->Impl == MFX_IMPL_TYPE_HARDWARE && desc->VendorID == 0x8086 &&
                       desc->AccelerationMode == MFX_ACCEL_MODE_VIA_D3D11 && desc->ApiVersion.Major >= 2;
        v->version = ((uint64_t)desc->ApiVersion.Major << 48) | ((uint64_t)desc->ApiVersion.Minor << 32);
        v->MFXDispReleaseImplDescription(v->loader, handle);
        if (!hardware) continue;
        /* A single computer can have two Intel GPUs. Never use the first one by assumption. */
        handle = NULL;
        s = v->MFXEnumImplementations(v->loader, i, MFX_IMPLCAPS_DEVICE_ID_EXTENDED, &handle);
        if (s != MFX_ERR_NONE) continue;
        mfxExtendedDeviceId* id = handle;
        int same = id->LUIDValid && !memcmp(id->DeviceLUID, &e->dev->adapter, sizeof(LUID));
        v->MFXDispReleaseImplDescription(v->loader, handle);
        if (!same) continue;
        s = v->MFXCreateSession(v->loader, i, &v->session);
        if (s != MFX_ERR_NONE) return status(s);
        return status(v->MFXVideoCORE_SetHandle(v->session, MFX_HANDLE_D3D11_DEVICE, e->dev->dev));
    }
}

static HRESULT parameters(Vpl* v, const EncAsk* ask, mfxVideoParam* par) {
    if (ask->format != ENC_NV12 || ask->mode != ENC_CONSTANT || ask->preset != ENC_BALANCED ||
        ask->b_frames || !ask->bitrate || ask->bitrate > 60000000 || ask->width > 1920 || ask->height > 1080)
        return E_INVALIDARG;
    if (ask->bitrate % 1000) return ENC_KILOBITS;
    if (ask->keyframe_every > UINT16_MAX) return ENC_KEYFRAMES;
    mfxVideoParam in = {0};
    in.AsyncDepth = 1;
    in.IOPattern = MFX_IOPATTERN_IN_VIDEO_MEMORY;
    in.mfx.CodecId = MFX_CODEC_AVC;
    in.mfx.CodecProfile = MFX_PROFILE_AVC_HIGH;
    in.mfx.TargetUsage = MFX_TARGETUSAGE_BALANCED;
    in.mfx.RateControlMethod = MFX_RATECONTROL_CBR;
    in.mfx.TargetKbps = (mfxU16)(ask->bitrate / 1000);
    in.mfx.GopPicSize = (mfxU16)ask->keyframe_every;
    in.mfx.GopRefDist = 1;
    in.mfx.GopOptFlag = MFX_GOP_CLOSED;
    mfxFrameInfo* f = &in.mfx.FrameInfo;
    f->FourCC = MFX_FOURCC_NV12;
    f->ChromaFormat = MFX_CHROMAFORMAT_YUV420;
    f->PicStruct = MFX_PICSTRUCT_PROGRESSIVE;
    f->FrameRateExtN = ask->rate_num;
    f->FrameRateExtD = ask->rate_den;
    f->CropW = (mfxU16)ask->width;
    f->CropH = (mfxU16)ask->height;
    f->Width = (mfxU16)((ask->width + 15) & ~15u);
    f->Height = (mfxU16)((ask->height + 15) & ~15u);
    *par = in;
    return status(v->MFXVideoENCODE_Query(v->session, &in, par));
}

static HRESULT vpl_can(Enc* e, EncCan* out) {
    Vpl v = {0};
    HRESULT hr = start(e, &v);
    /* Deliberately offer only this range. Query the exact request again at open. */
    EncAsk ask = {.format = ENC_NV12, .mode = ENC_CONSTANT, .preset = ENC_BALANCED, .rate_num = 60, .rate_den = 1,
                  .keyframe_every = 60, .bitrate = 12000000, .width = 640, .height = 360};
    mfxVideoParam par;
    if (SUCCEEDED(hr)) hr = parameters(&v, &ask, &par);
    ask.width = 1920;
    ask.height = 1080;
    ask.bitrate = 60000000;
    if (SUCCEEDED(hr)) hr = parameters(&v, &ask, &par);
    if (SUCCEEDED(hr))
        *out = (EncCan){.formats = ENC_NV12, .modes = ENC_CONSTANT, .presets = ENC_BALANCED,
                        .min_width = 640, .min_height = 360, .max_width = 1920, .max_height = 1080,
                        .bitrate = ask.bitrate, .version = v.version};
    finish(&v);
    return hr;
}

static HRESULT vpl_open(Enc* e) {
    Vpl* v = e->own = wm_alloc(sizeof(Vpl));
    if (!v) return E_OUTOFMEMORY;
    HRESULT hr = start(e, v);
    if (FAILED(hr)) return hr;
    mfxVideoParam par;
    hr = parameters(v, &e->ask, &par);
    if (FAILED(hr)) return hr;
    mfxStatus s = v->MFXVideoENCODE_Init(v->session, &par);
    v->initialized = s >= 0;
    if (s != MFX_ERR_NONE) return status(s);
    mfxVideoParam actual = {0};
    s = v->MFXVideoENCODE_GetVideoParam(v->session, &actual);
    if (s != MFX_ERR_NONE) return status(s);
    mfxInfoMFX* m = &actual.mfx;
    uint32_t multiplier = m->BRCParamMultiplier ? m->BRCParamMultiplier : 1;
    if (m->CodecId != MFX_CODEC_AVC || m->FrameInfo.FourCC != MFX_FOURCC_NV12 ||
        m->FrameInfo.CropW != e->ask.width || m->FrameInfo.CropH != e->ask.height ||
        (uint64_t)m->FrameInfo.FrameRateExtN * e->ask.rate_den != (uint64_t)e->ask.rate_num * m->FrameInfo.FrameRateExtD ||
        m->GopRefDist != 1 || m->GopPicSize != e->ask.keyframe_every || m->RateControlMethod != MFX_RATECONTROL_CBR ||
        (uint64_t)m->TargetKbps * multiplier * 1000 != e->ask.bitrate || m->TargetUsage != MFX_TARGETUSAGE_BALANCED)
        return ENC_CHANGED;
    uint64_t bytes = (uint64_t)m->BufferSizeInKB * multiplier * 1000;
    if (!bytes || bytes > 64 * 1024 * 1024) return E_OUTOFMEMORY;
    v->bits.MaxLength = (mfxU32)bytes;
    v->bits.Data = wm_alloc(v->bits.MaxLength);
    return v->bits.Data ? S_OK : E_OUTOFMEMORY;
}

/* The encoder reads whole macroblocks, and what's outside the picture is the caller's to fill. So its
 * last two columns and rows go on into the padding: two, as NV12 has a pixel of colour for each. */
static void pad(Enc* e, Tex11* from, ID3D11Texture2D* into, UINT width, UINT height) {
    UINT w = e->ask.width, h = e->ask.height;
    UINT wide = (w + 15) & ~15u, high = (h + 15) & ~15u;
    if (wide > width) wide = width;
    if (high > height) high = height;
    for (UINT y = 0; y < high; y = y ? y + 2 : h) {
        for (UINT x = y ? 0 : w; x < wide; x = x ? x + 2 : w) {
            D3D11_BOX box = {.left = x ? w - 2 : 0, .top = y ? h - 2 : 0, .right = w, .bottom = h, .back = 1};
            ID3D11DeviceContext1_CopySubresourceRegion(e->dev->ctx, (ID3D11Resource*)into, 0, x, y, 0, (ID3D11Resource*)from->tex, 0,
                                                       &box);
        }
    }
}

static HRESULT vpl_copy(Enc* e, uint32_t at, Tex11* from) {
    Vpl* v = e->own;
    release_input(v, at);
    mfxFrameSurface1* surface = NULL;
    mfxStatus s = v->MFXMemory_GetSurfaceForEncode(v->session, &surface);
    if (s != MFX_ERR_NONE) return status(s);
    v->input[at] = surface;
    mfxHDL handle = NULL;
    mfxResourceType type;
    s = surface->FrameInterface->GetNativeHandle(surface, &handle, &type);
    if (s != MFX_ERR_NONE) return status(s);
    if (type != MFX_RESOURCE_DX11_TEXTURE || !handle) return ENC_NO_ENCODER;
    /* The surface owns this reference. Restrict the copy to the crop, not its padded allocation. */
    ID3D11Texture2D* tex = handle;
    ID3D11Device* dev = NULL;
    ID3D11Texture2D_GetDevice(tex, &dev);
    int same = dev == e->dev->dev;
    WM_RELEASE(dev);
    if (!same) return ENC_ELSEWHERE;
    D3D11_TEXTURE2D_DESC desc;
    ID3D11Texture2D_GetDesc(tex, &desc);
    if (desc.ArraySize != 1 || desc.Format != DXGI_FORMAT_NV12) return ENC_NO_ENCODER;
    Tex11 into = {.dev = e->dev, .tex = tex, .width = desc.Width, .height = desc.Height, .format = desc.Format, .kind = WM11_GPU};
    HRESULT hr = wm11_copy_corner(from, &into, e->ask.width, e->ask.height);
    if (SUCCEEDED(hr)) pad(e, from, tex, desc.Width, desc.Height);
    return hr;
}

static HRESULT submit(Vpl* v, mfxFrameSurface1* surface, int key) {
    if (v->pending) return ENC_FULL;
    mfxEncodeCtrl ctrl = {0};
    if (key) ctrl.FrameType = MFX_FRAMETYPE_I | MFX_FRAMETYPE_REF | MFX_FRAMETYPE_IDR;
    v->bits.DataLength = v->bits.DataOffset = 0;
    mfxSyncPoint point = NULL;
    mfxStatus s = v->MFXVideoENCODE_EncodeFrameAsync(v->session, key ? &ctrl : NULL, surface, &v->bits, &point);
    if (s == MFX_WRN_DEVICE_BUSY) return ENC_FULL;
    if (s == MFX_ERR_MORE_DATA) return S_OK;
    if (s != MFX_ERR_NONE) return status(s);
    if (!point) return E_UNEXPECTED;
    v->pending = point;
    /* A drain needs another call with no input once this packet has been read. */
    return surface ? S_OK : ENC_FULL;
}

static HRESULT vpl_put(Enc* e, uint32_t at, int key) {
    Vpl* v = e->own;
    v->input[at]->Data.TimeStamp = e->number[at];
    HRESULT hr = submit(v, v->input[at], key);
    if (hr == S_OK) release_input(v, at);
    return hr;
}

static HRESULT vpl_end(Enc* e) { return submit(e->own, NULL, 0); }

static HRESULT vpl_next(Enc* e, uint32_t ms, EncOut* out) {
    Vpl* v = e->own;
    if (!v->pending) return S_FALSE;
    mfxStatus s = v->MFXVideoCORE_SyncOperation(v->session, v->pending, ms);
    if (s == MFX_WRN_IN_EXECUTION) return S_FALSE;
    if (s != MFX_ERR_NONE) return status(s);
    mfxBitstream* b = &v->bits;
    if (!b->DataLength || b->DataOffset > b->MaxLength || b->DataLength > b->MaxLength - b->DataOffset)
        return E_UNEXPECTED;
    *out = (EncOut){.data = b->Data + b->DataOffset, .size = b->DataLength, .number = b->TimeStamp};
    return S_OK;
}

static void vpl_read(Enc* e) { ((Vpl*)e->own)->pending = NULL; }

static HRESULT vpl_header(Enc* e, uint8_t* out, size_t room, size_t* n) {
    Vpl* v = e->own;
    uint8_t sps[512], pps[512];
    mfxExtCodingOptionSPSPPS sets = {.Header = {MFX_EXTBUFF_CODING_OPTION_SPSPPS, sizeof sets},
                                      .SPSBuffer = sps, .PPSBuffer = pps, .SPSBufSize = sizeof sps, .PPSBufSize = sizeof pps};
    mfxExtBuffer* ext = &sets.Header;
    mfxVideoParam par = {.ExtParam = &ext, .NumExtParam = 1};
    mfxStatus s = v->MFXVideoENCODE_GetVideoParam(v->session, &par);
    if (s != MFX_ERR_NONE) return status(s);
    if (!sets.SPSBufSize || !sets.PPSBufSize || sets.SPSBufSize > sizeof sps || sets.PPSBufSize > sizeof pps ||
        sets.SPSBufSize + sets.PPSBufSize > room) return E_UNEXPECTED;
    memcpy(out, sps, sets.SPSBufSize);
    memcpy(out + sets.SPSBufSize, pps, sets.PPSBufSize);
    *n = sets.SPSBufSize + sets.PPSBufSize;
    return S_OK;
}

static void vpl_close(Enc* e) {
    if (e->own) finish(e->own);
    wm_free(e->own);
    e->own = NULL;
}

const EncApi enc_vpl = {.library = L"libvpl.dll", .load = vpl_load, .can = vpl_can, .open = vpl_open,
                        .copy = vpl_copy, .put = vpl_put, .next = vpl_next, .read = vpl_read,
                        .end = vpl_end, .close = vpl_close, .header = vpl_header};
#else
static HRESULT unavailable(Enc* e, uint64_t* version) { return ENC_NO_LIBRARY; }
const EncApi enc_vpl = {.library = L"libvpl.dll", .load = unavailable};
#endif
