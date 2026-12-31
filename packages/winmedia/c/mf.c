/* The H.264 encoder a graphics driver gives Media Foundation: NVIDIA's, AMD's and Intel's alike.
 * mfplat.dll is Windows' own, but an edition without its media features has none, so everything's looked
 * up as the program runs. */
#include "encode.h"
#include <mfapi.h>
#include <mferror.h>
#include <mfidl.h>
#include <mftransform.h>
#include <icodecapi.h>
/* Last: the Windows SDK's needs the macros of the others. */
#include <codecapi.h>

/* mingw-w64 has neither of these. */
static const GUID adapter_luid = {0x1d39518c, 0xe220, 0x4da8, {0xa0, 0x7f, 0xba, 0x17, 0x25, 0x52, 0xd6, 0xb1}};
typedef HRESULT(WINAPI* Enum2)(GUID, UINT32, const MFT_REGISTER_TYPE_INFO*, const MFT_REGISTER_TYPE_INFO*, IMFAttributes*,
                               IMFActivate***, UINT32*);

static const GUID rate_mode = {STATIC_CODECAPI_AVEncCommonRateControlMode};
static const GUID mean_rate = {STATIC_CODECAPI_AVEncCommonMeanBitRate};
static const GUID peak_rate = {STATIC_CODECAPI_AVEncCommonMaxBitRate};
static const GUID buffer_size = {STATIC_CODECAPI_AVEncCommonBufferSize};
static const GUID quality = {STATIC_CODECAPI_AVEncCommonQuality};
static const GUID speed = {STATIC_CODECAPI_AVEncCommonQualityVsSpeed};
static const GUID gop_size = {STATIC_CODECAPI_AVEncMPVGOPSize};
static const GUID b_count = {STATIC_CODECAPI_AVEncMPVDefaultBPictureCount};
static const GUID low_latency = {STATIC_CODECAPI_AVLowLatencyMode};
static const GUID force_key = {STATIC_CODECAPI_AVEncVideoForceKeyFrame};

typedef struct Fns {
    HRESULT(WINAPI* start)(ULONG, DWORD);
    HRESULT(WINAPI* stop)(void);
    Enum2 list;
    HRESULT(WINAPI* attributes)(IMFAttributes**, UINT32);
    HRESULT(WINAPI* type)(IMFMediaType**);
    HRESULT(WINAPI* sample)(IMFSample**);
    HRESULT(WINAPI* surface)(REFIID, IUnknown*, UINT, BOOL, IMFMediaBuffer**);
    HRESULT(WINAPI* manager)(UINT*, IMFDXGIDeviceManager**);
} Fns;

typedef struct Mf {
    Fns f;
    CO_MTA_USAGE_COOKIE com;
    int started;
    IMFActivate* maker;
    IMFTransform* t;
    IMFMediaEventGenerator* events;
    ICodecAPI* codec;
    IMFDXGIDeviceManager* manager;
    uint32_t wants;     /* frames it has asked for and not got */
    uint32_t has;       /* packets it has said are there */
    int drained, begun; /* it said everything's out; it was told a stream starts */
    int draining;       /* it was told the stream ends, and no other has started */
    int64_t span;       /* what one frame is, in units of 100 ns */
    IMFMediaBuffer* packet;
} Mf;

void* (*enc_mf_find)(const char* name);

static void* named(HMODULE dll, const char* name) { return enc_mf_find ? enc_mf_find(name) : (void*)GetProcAddress(dll, name); }

static int find(HMODULE dll, Fns* f) {
    *(void**)(void*)&f->start = named(dll, "MFStartup");
    *(void**)(void*)&f->stop = named(dll, "MFShutdown");
    *(void**)(void*)&f->list = named(dll, "MFTEnum2");
    *(void**)(void*)&f->attributes = named(dll, "MFCreateAttributes");
    *(void**)(void*)&f->type = named(dll, "MFCreateMediaType");
    *(void**)(void*)&f->sample = named(dll, "MFCreateSample");
    *(void**)(void*)&f->surface = named(dll, "MFCreateDXGISurfaceBuffer");
    *(void**)(void*)&f->manager = named(dll, "MFCreateDXGIDeviceManager");
    return f->start && f->stop && f->list && f->attributes && f->type && f->sample && f->surface && f->manager;
}

static HRESULT mf_load(Enc* e, uint64_t* version) {
    Fns f;
    (void)version; /* the driver's is what counts, and `can` asks for that */
    /* MFTEnum2, the newest, is there from Windows 10 1703. */
    return find(e->dll, &f) ? S_OK : ENC_NO_LIBRARY;
}

static HRESULT set(Mf* m, const GUID* what, uint32_t value) {
    VARIANT v = {.vt = VT_UI4, .ulVal = value};
    return ICodecAPI_SetValue(m->codec, what, &v);
}

static HRESULT set_bool(Mf* m, const GUID* what, int on) {
    VARIANT v = {.vt = VT_BOOL, .boolVal = on ? VARIANT_TRUE : VARIANT_FALSE};
    return ICodecAPI_SetValue(m->codec, what, &v);
}

static HRESULT set_pair(IMFMediaType* t, const GUID* key, uint32_t high, uint32_t low) {
    return IMFMediaType_SetUINT64(t, key, (uint64_t)high << 32 | low);
}

/* The driver's encoder for the GPU the device is on. */
static HRESULT begin(Enc* e, Mf* m) {
    if (!find(e->dll, &m->f)) return ENC_NO_LIBRARY;
    /* The thread may have no COM, or another may use the encoder next, so the process keeps one. */
    HRESULT hr = CoIncrementMTAUsage(&m->com);
    if (FAILED(hr)) return hr;
    hr = m->f.start(MF_VERSION, MFSTARTUP_LITE);
    if (FAILED(hr)) return hr;
    m->started = 1;
    IMFAttributes* where = NULL;
    IMFActivate** found = NULL;
    UINT32 count = 0;
    hr = m->f.attributes(&where, 1);
    if (SUCCEEDED(hr)) hr = IMFAttributes_SetBlob(where, &adapter_luid, (const UINT8*)&e->dev->adapter, sizeof(LUID));
    if (SUCCEEDED(hr)) {
        MFT_REGISTER_TYPE_INFO out = {MFMediaType_Video, MFVideoFormat_H264};
        hr = m->f.list(MFT_CATEGORY_VIDEO_ENCODER, MFT_ENUM_FLAG_HARDWARE | MFT_ENUM_FLAG_SORTANDFILTER, NULL, &out, where, &found,
                       &count);
    }
    WM_RELEASE(where);
    if (FAILED(hr)) return hr;
    if (count) {
        m->maker = found[0];
        IMFActivate_AddRef(m->maker);
    }
    for (UINT32 i = 0; i < count; i++) IMFActivate_Release(found[i]);
    CoTaskMemFree(found);
    if (!count) return ENC_NO_ENCODER;
    IMFAttributes* a = NULL;
    UINT token = 0;
    hr = IMFActivate_ActivateObject(m->maker, &IID_IMFTransform, (void**)&m->t);
    if (SUCCEEDED(hr)) hr = IMFTransform_GetAttributes(m->t, &a);
    /* A driver's encoder answers with events, and does nothing until it's told that's understood. */
    if (SUCCEEDED(hr)) hr = IMFAttributes_SetUINT32(a, &MF_TRANSFORM_ASYNC_UNLOCK, TRUE);
    WM_RELEASE(a);
    if (SUCCEEDED(hr)) hr = IMFTransform_QueryInterface(m->t, &IID_IMFMediaEventGenerator, (void**)&m->events);
    if (SUCCEEDED(hr)) hr = IMFTransform_QueryInterface(m->t, &IID_ICodecAPI, (void**)&m->codec);
    if (SUCCEEDED(hr)) hr = m->f.manager(&token, &m->manager);
    if (SUCCEEDED(hr)) hr = IMFDXGIDeviceManager_ResetDevice(m->manager, (IUnknown*)e->dev->dev, token);
    if (SUCCEEDED(hr)) hr = IMFTransform_ProcessMessage(m->t, MFT_MESSAGE_SET_D3D_MANAGER, (ULONG_PTR)m->manager);
    return hr;
}

static void finish(Mf* m) {
    WM_RELEASE(m->packet);
    if (m->t) {
        if (m->begun) {
            IMFTransform_ProcessMessage(m->t, MFT_MESSAGE_COMMAND_FLUSH, 0);
            IMFTransform_ProcessMessage(m->t, MFT_MESSAGE_NOTIFY_END_OF_STREAM, 0);
            IMFTransform_ProcessMessage(m->t, MFT_MESSAGE_NOTIFY_END_STREAMING, 0);
        }
        IMFTransform_ProcessMessage(m->t, MFT_MESSAGE_SET_D3D_MANAGER, 0);
    }
    WM_RELEASE(m->codec);
    WM_RELEASE(m->events);
    /* Its thread and its hold on the device end with this, and not with the last reference. */
    if (m->maker) IMFActivate_ShutdownObject(m->maker);
    WM_RELEASE(m->t);
    WM_RELEASE(m->maker);
    WM_RELEASE(m->manager);
    if (m->started) m->f.stop();
    if (m->com) CoDecrementMTAUsage(m->com);
    wm_free(m);
}

static HRESULT output_type(Mf* m, const EncAsk* a) {
    IMFMediaType* t = NULL;
    HRESULT hr = m->f.type(&t);
    if (SUCCEEDED(hr)) hr = IMFMediaType_SetGUID(t, &MF_MT_MAJOR_TYPE, &MFMediaType_Video);
    if (SUCCEEDED(hr)) hr = IMFMediaType_SetGUID(t, &MF_MT_SUBTYPE, &MFVideoFormat_H264);
    if (SUCCEEDED(hr)) hr = IMFMediaType_SetUINT32(t, &MF_MT_AVG_BITRATE, a->bitrate ? (UINT32)a->bitrate : 8000000);
    if (SUCCEEDED(hr)) hr = set_pair(t, &MF_MT_FRAME_SIZE, a->width, a->height);
    if (SUCCEEDED(hr)) hr = set_pair(t, &MF_MT_FRAME_RATE, a->rate_num, a->rate_den);
    if (SUCCEEDED(hr)) hr = set_pair(t, &MF_MT_PIXEL_ASPECT_RATIO, 1, 1);
    if (SUCCEEDED(hr)) hr = IMFMediaType_SetUINT32(t, &MF_MT_INTERLACE_MODE, MFVideoInterlace_Progressive);
    if (SUCCEEDED(hr)) hr = IMFMediaType_SetUINT32(t, &MF_MT_MPEG2_PROFILE, eAVEncH264VProfile_High);
    if (SUCCEEDED(hr)) hr = IMFMediaType_SetUINT32(t, &MF_MT_VIDEO_PRIMARIES, MFVideoPrimaries_BT709);
    if (SUCCEEDED(hr)) hr = IMFMediaType_SetUINT32(t, &MF_MT_TRANSFER_FUNCTION, MFVideoTransFunc_709);
    if (SUCCEEDED(hr)) hr = IMFMediaType_SetUINT32(t, &MF_MT_YUV_MATRIX, MFVideoTransferMatrix_BT709);
    if (SUCCEEDED(hr)) hr = IMFMediaType_SetUINT32(t, &MF_MT_VIDEO_NOMINAL_RANGE, MFNominalRange_16_235);
    if (SUCCEEDED(hr)) hr = IMFTransform_SetOutputType(m->t, 0, t, 0);
    WM_RELEASE(t);
    return hr;
}

static HRESULT input_type(Mf* m, const EncAsk* a) {
    IMFMediaType* t = NULL;
    HRESULT hr = m->f.type(&t);
    if (SUCCEEDED(hr)) hr = IMFMediaType_SetGUID(t, &MF_MT_MAJOR_TYPE, &MFMediaType_Video);
    if (SUCCEEDED(hr)) hr = IMFMediaType_SetGUID(t, &MF_MT_SUBTYPE, &MFVideoFormat_NV12);
    if (SUCCEEDED(hr)) hr = set_pair(t, &MF_MT_FRAME_SIZE, a->width, a->height);
    if (SUCCEEDED(hr)) hr = set_pair(t, &MF_MT_FRAME_RATE, a->rate_num, a->rate_den);
    if (SUCCEEDED(hr)) hr = set_pair(t, &MF_MT_PIXEL_ASPECT_RATIO, 1, 1);
    if (SUCCEEDED(hr)) hr = IMFMediaType_SetUINT32(t, &MF_MT_INTERLACE_MODE, MFVideoInterlace_Progressive);
    if (SUCCEEDED(hr)) hr = IMFTransform_SetInputType(m->t, 0, t, 0);
    WM_RELEASE(t);
    return hr;
}

/* Media Foundation has no question for the sizes an encoder takes. Asking whether it would take a type
 * doesn't do, since a driver's encoder says yes to any: it has to be given one. */
static int takes(Mf* m, const uint32_t size[2]) {
    EncAsk a = {.width = size[0], .height = size[1], .rate_num = 30, .rate_den = 1, .bitrate = 4000000};
    return SUCCEEDED(output_type(m, &a)) && SUCCEEDED(input_type(m, &a));
}

static int modifies(Mf* m, const GUID* what, uint32_t value) {
    return ICodecAPI_IsSupported(m->codec, what) == S_OK && SUCCEEDED(set(m, what, value));
}

static HRESULT ask_all(Mf* m, EncCan* out) {
    out->formats = ENC_NV12;
    if (modifies(m, &rate_mode, eAVEncCommonRateControlMode_Quality) && modifies(m, &quality, 70)) out->modes |= ENC_QUALITY;
    if (modifies(m, &rate_mode, eAVEncCommonRateControlMode_PeakConstrainedVBR)) out->modes |= ENC_VARIABLE;
    if (modifies(m, &rate_mode, eAVEncCommonRateControlMode_CBR)) out->modes |= ENC_CONSTANT;
    out->presets = ENC_BALANCED;
    if (modifies(m, &speed, 0) && modifies(m, &speed, 100)) out->presets |= ENC_FAST | ENC_BEST;
    if (modifies(m, &b_count, 1)) out->b_frames = 1;
    if (out->b_frames && modifies(m, &b_count, 2)) out->b_frames = 2;
    /* The driver has no more to say about these, so it's what H.264 has at its highest level. */
    out->bitrate = enc_level_bits(62);
    return set(m, &mean_rate, 4000000);
}

/* A new one of the same kind as the last, without its settings. */
static HRESULT renew(Enc* e, Mf** m) {
    finish(*m);
    *m = wm_alloc(sizeof **m);
    return *m ? begin(e, *m) : E_OUTOFMEMORY;
}

/* An encoder that refused a type refuses all after it, so the sizes go up until one is refused, and
 * then down with a new encoder. */
static HRESULT ask_sizes(Enc* e, Mf** m, EncCan* out) {
    static const uint32_t up[][2] = {{1280, 720}, {1920, 1088}, {3840, 2160}, {4096, 2304}, {4096, 4096}, {8192, 4320}, {8192, 8192}};
    static const uint32_t down[][2] = {{256, 256}, {256, 128}, {160, 128}, {128, 128}, {128, 96}, {96, 96}, {64, 64}, {32, 32}, {16, 16}};
    for (size_t i = 0; i < sizeof up / sizeof *up && takes(*m, up[i]); i++) {
        out->max_width = up[i][0];
        out->max_height = up[i][1];
    }
    HRESULT hr = renew(e, m);
    if (SUCCEEDED(hr)) hr = set(*m, &rate_mode, eAVEncCommonRateControlMode_CBR);
    if (FAILED(hr)) return hr;
    for (size_t i = 0; i < sizeof down / sizeof *down && takes(*m, down[i]); i++) {
        out->min_width = down[i][0];
        out->min_height = down[i][1];
    }
    return out->max_width && out->min_width ? S_OK : ENC_NO_ENCODER;
}

/* The version of the GPU's driver, whose encoder it is. */
static HRESULT driver(Dev11* d, uint64_t* version) {
    IDXGIDevice* dxgi = NULL;
    IDXGIAdapter* adapter = NULL;
    LARGE_INTEGER v = {0};
    HRESULT hr = ID3D11Device_QueryInterface(d->dev, &IID_IDXGIDevice, (void**)&dxgi);
    if (SUCCEEDED(hr)) hr = IDXGIDevice_GetAdapter(dxgi, &adapter);
    if (SUCCEEDED(hr)) hr = IDXGIAdapter_CheckInterfaceSupport(adapter, &IID_IDXGIDevice, &v);
    WM_RELEASE(adapter);
    WM_RELEASE(dxgi);
    *version = (uint64_t)v.QuadPart;
    return hr;
}

static HRESULT mf_can(Enc* e, EncCan* out) {
    Mf* m = wm_alloc(sizeof *m);
    if (!m) return E_OUTOFMEMORY;
    HRESULT hr = begin(e, m);
    if (SUCCEEDED(hr)) hr = driver(e->dev, &out->version);
    if (SUCCEEDED(hr)) hr = ask_all(m, out);
    if (SUCCEEDED(hr)) hr = ask_sizes(e, &m, out);
    if (m) finish(m);
    return hr;
}

static HRESULT start_stream(Mf* m) {
    HRESULT hr = S_OK;
    if (!m->begun) hr = IMFTransform_ProcessMessage(m->t, MFT_MESSAGE_NOTIFY_BEGIN_STREAMING, 0);
    m->begun = 1;
    m->drained = m->draining = 0;
    m->wants = 0;
    return FAILED(hr) ? hr : IMFTransform_ProcessMessage(m->t, MFT_MESSAGE_NOTIFY_START_OF_STREAM, 0);
}

static HRESULT mf_open(Enc* e) {
    const EncAsk* a = &e->ask;
    Mf* m = wm_alloc(sizeof *m);
    if (!m) return E_OUTOFMEMORY;
    e->own = m;
    m->span = (int64_t)(10000000ull * a->rate_den / a->rate_num);
    if (m->span < 1) m->span = 1;
    HRESULT hr = begin(e, m);
    /* Drivers differ in whether these hold when they're set after the types, and all take them before. */
    if (SUCCEEDED(hr))
        hr = set(m, &rate_mode,
                 a->mode == ENC_CONSTANT   ? eAVEncCommonRateControlMode_CBR
                 : a->mode == ENC_VARIABLE ? eAVEncCommonRateControlMode_PeakConstrainedVBR
                                           : eAVEncCommonRateControlMode_Quality);
    if (a->mode == ENC_QUALITY) {
        /* From 1, the best, to 51 here, and from 100, the best, to 1 there. */
        if (SUCCEEDED(hr)) hr = set(m, &quality, 100 - (a->quality - 1) * 99 / 50);
    } else {
        if (SUCCEEDED(hr)) hr = set(m, &mean_rate, (uint32_t)a->bitrate);
        if (SUCCEEDED(hr) && a->mode == ENC_VARIABLE) hr = set(m, &peak_rate, (uint32_t)a->peak);
        /* A second of it, in bytes, where the driver lets that be said. */
        if (SUCCEEDED(hr) && ICodecAPI_IsSupported(m->codec, &buffer_size) == S_OK)
            set(m, &buffer_size, (uint32_t)((a->mode == ENC_VARIABLE ? a->peak : a->bitrate) / 8));
    }
    if (SUCCEEDED(hr) && a->preset != ENC_BALANCED) hr = set(m, &speed, a->preset == ENC_FAST ? 0 : 100);
    if (SUCCEEDED(hr)) hr = set(m, &gop_size, a->keyframe_every);
    if (SUCCEEDED(hr) && a->b_frames) hr = set(m, &b_count, a->b_frames);
    if (SUCCEEDED(hr) && !a->b_frames) {
        if (ICodecAPI_IsSupported(m->codec, &b_count) == S_OK) set(m, &b_count, 0);
        hr = set_bool(m, &low_latency, 1);
    }
    if (SUCCEEDED(hr)) hr = output_type(m, a);
    if (SUCCEEDED(hr)) hr = input_type(m, a);
    return FAILED(hr) ? hr : start_stream(m);
}

/* Takes the events that have come. */
static HRESULT listen(Mf* m) {
    for (;;) {
        IMFMediaEvent* event = NULL;
        MediaEventType kind = MEUnknown;
        HRESULT said = S_OK;
        HRESULT hr = IMFMediaEventGenerator_GetEvent(m->events, MF_EVENT_FLAG_NO_WAIT, &event);
        if (hr == MF_E_NO_EVENTS_AVAILABLE) return S_OK;
        if (FAILED(hr)) return hr;
        hr = IMFMediaEvent_GetType(event, &kind);
        if (SUCCEEDED(hr)) hr = IMFMediaEvent_GetStatus(event, &said);
        IMFMediaEvent_Release(event);
        if (FAILED(hr)) return hr;
        if (FAILED(said)) return said;
        if (kind == METransformNeedInput) m->wants++;
        if (kind == METransformHaveOutput) m->has++;
        if (kind == METransformDrainComplete) m->drained = 1;
    }
}

static HRESULT mf_put(Enc* e, uint32_t at, int key) {
    Mf* m = e->own;
    HRESULT hr = listen(m);
    if (SUCCEEDED(hr) && m->drained) {
        hr = start_stream(m);
        if (SUCCEEDED(hr)) hr = listen(m);
    }
    if (FAILED(hr)) return hr;
    /* What it asked for before the end isn't for the next stream. */
    if (m->draining) return ENC_FULL;
    if (!m->wants) return ENC_FULL;
    IMFMediaBuffer* b = NULL;
    IMF2DBuffer* flat = NULL;
    IMFSample* s = NULL;
    DWORD size = 0;
    if (key) hr = set(m, &force_key, 1);
    if (SUCCEEDED(hr)) hr = m->f.surface(&IID_ID3D11Texture2D, (IUnknown*)e->in[at]->tex, 0, FALSE, &b);
    /* A new buffer of a texture says it's empty. */
    if (SUCCEEDED(hr)) hr = IMFMediaBuffer_QueryInterface(b, &IID_IMF2DBuffer, (void**)&flat);
    if (SUCCEEDED(hr)) hr = IMF2DBuffer_GetContiguousLength(flat, &size);
    if (SUCCEEDED(hr)) hr = IMFMediaBuffer_SetCurrentLength(b, size);
    if (SUCCEEDED(hr)) hr = m->f.sample(&s);
    if (SUCCEEDED(hr)) hr = IMFSample_AddBuffer(s, b);
    /* The driver shares out its bits by these, so they're steady, and the frame's number is read back
     * out of its packet's. */
    if (SUCCEEDED(hr)) hr = IMFSample_SetSampleTime(s, (LONGLONG)e->number[at] * m->span);
    if (SUCCEEDED(hr)) hr = IMFSample_SetSampleDuration(s, m->span);
    if (SUCCEEDED(hr)) hr = IMFTransform_ProcessInput(m->t, 0, s, 0);
    WM_RELEASE(flat);
    WM_RELEASE(b);
    WM_RELEASE(s);
    if (hr == MF_E_NOTACCEPTING) return ENC_FULL;
    if (SUCCEEDED(hr)) m->wants--;
    return hr;
}

static HRESULT mf_next(Enc* e, uint32_t ms, EncOut* out) {
    (void)ms;
    Mf* m = e->own;
    HRESULT hr = listen(m);
    if (FAILED(hr)) return hr;
    if (!m->has) return S_FALSE;
    MFT_OUTPUT_DATA_BUFFER o = {0};
    DWORD status = 0;
    hr = IMFTransform_ProcessOutput(m->t, 0, 1, &o, &status);
    if (o.pEvents) IMFCollection_Release(o.pEvents);
    m->has--;
    if (hr == MF_E_TRANSFORM_STREAM_CHANGE) {
        /* The first packet is also when its header is known, which it says this way. */
        IMFMediaType* t = NULL;
        hr = IMFTransform_GetOutputAvailableType(m->t, 0, 0, &t);
        if (SUCCEEDED(hr)) hr = IMFTransform_SetOutputType(m->t, 0, t, 0);
        WM_RELEASE(t);
        return FAILED(hr) ? hr : S_FALSE;
    }
    if (hr == MF_E_TRANSFORM_NEED_MORE_INPUT) return S_FALSE;
    if (FAILED(hr)) return hr;
    if (!o.pSample) return S_FALSE;
    LONGLONG time = 0;
    BYTE* data = NULL;
    DWORD size = 0;
    hr = IMFSample_GetSampleTime(o.pSample, &time);
    if (SUCCEEDED(hr)) hr = IMFSample_ConvertToContiguousBuffer(o.pSample, &m->packet);
    IMFSample_Release(o.pSample);
    if (SUCCEEDED(hr)) hr = IMFMediaBuffer_Lock(m->packet, &data, NULL, &size);
    if (FAILED(hr)) {
        WM_RELEASE(m->packet);
        return hr;
    }
    out->data = data;
    out->size = size;
    out->number = (uint64_t)((time + m->span / 2) / m->span);
    return S_OK;
}

static void mf_read(Enc* e) {
    Mf* m = e->own;
    IMFMediaBuffer_Unlock(m->packet);
    WM_RELEASE(m->packet);
}

static HRESULT mf_end(Enc* e) {
    Mf* m = e->own;
    HRESULT hr = IMFTransform_ProcessMessage(m->t, MFT_MESSAGE_NOTIFY_END_OF_STREAM, 0);
    if (SUCCEEDED(hr)) hr = IMFTransform_ProcessMessage(m->t, MFT_MESSAGE_COMMAND_DRAIN, 0);
    if (SUCCEEDED(hr)) m->draining = 1;
    return hr;
}

/* A transform that's let go while it's at work isn't safe: NVIDIA's has work in a system queue that
 * then uses what's freed, and that ended one program in three. So everything comes out of it first.
 * Its last piece of work is what says so, and goes on for a moment after that, which nothing tells
 * the end of. Half a millisecond was enough, and this is a hundred times that. One whose GPU is gone may
 * never answer, so it isn't asked. */
static void settle(Enc* e, Mf* m) {
    ULONGLONG until = GetTickCount64() + 2000;
    HRESULT hr = wm11_device_status(e->dev);
    /* A frame may wait for the end of the stream before it, and then that end is still to come. */
    if (SUCCEEDED(hr) && m->begun && !m->drained && !m->draining) hr = mf_end(e);
    while (m->begun && !m->drained && SUCCEEDED(hr) && SUCCEEDED(wm11_device_status(e->dev)) && GetTickCount64() < until) {
        EncOut out;
        hr = mf_next(e, 0, &out);
        if (hr == S_OK) mf_read(e);
        if (hr == S_FALSE) enc_nap();
    }
    if (m->begun) Sleep(50);
}

static void mf_close(Enc* e) {
    Mf* m = e->own;
    if (!m) return;
    if (m->packet) mf_read(e);
    settle(e, m);
    finish(m);
    e->own = NULL;
}

static HRESULT mf_header(Enc* e, uint8_t* out, size_t room, size_t* n) {
    Mf* m = e->own;
    IMFMediaType* t = NULL;
    UINT32 size = 0;
    HRESULT hr = IMFTransform_GetOutputCurrentType(m->t, 0, &t);
    if (SUCCEEDED(hr)) hr = IMFMediaType_GetBlob(t, &MF_MT_MPEG_SEQUENCE_HEADER, out, (UINT32)room, &size);
    WM_RELEASE(t);
    *n = SUCCEEDED(hr) ? size : 0;
    return hr;
}

const EncApi enc_mf = {.library = L"mfplat.dll",
                       .load = mf_load,
                       .can = mf_can,
                       .open = mf_open,
                       .put = mf_put,
                       .next = mf_next,
                       .read = mf_read,
                       .end = mf_end,
                       .close = mf_close,
                       .header = mf_header};
