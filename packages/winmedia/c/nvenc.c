/* NVIDIA's encoder, through nvEncodeAPI64.dll, which its driver puts in the system's folder. The
 * header is NVIDIA's own (vendor/nvenc). */
#include "encode.h"
#include "../vendor/nvenc/nvEncodeAPI.h"

typedef NVENCSTATUS(NVENCAPI* CreateInstance)(NV_ENCODE_API_FUNCTION_LIST*);
typedef NVENCSTATUS(NVENCAPI* MaxVersion)(uint32_t*);

typedef struct Nv {
    NV_ENCODE_API_FUNCTION_LIST f;
    void* session;
    NV_ENC_REGISTERED_PTR input[ENC_MOST_SLOTS];
    NV_ENC_INPUT_PTR mapped[ENC_MOST_SLOTS];
    /* Packets come out in the order of these, whatever order the frames are encoded in. The last event
     * is for the end. */
    NV_ENC_OUTPUT_PTR output[ENC_MOST_SLOTS];
    HANDLE done[ENC_MOST_SLOTS + 1];
    uint8_t registered[ENC_MOST_SLOTS + 1];
    uint32_t from;  /* the output that's next */
    uint32_t given; /* outputs in use */
    uint32_t ready; /* of those, the ones it has begun, which will be done without more frames */
    int locked;
    int told; /* of an end, whose event may still be on its way */
    ULONGLONG told_until; /* when it's waited for no longer */
} Nv;

/* How long the driver may take to say that it's done, in milliseconds. */
enum { LATEST = 2000 };

static HRESULT code(NVENCSTATUS s) {
    switch (s) {
    case NV_ENC_SUCCESS: return S_OK;
    case NV_ENC_ERR_DEVICE_NOT_EXIST: return DXGI_ERROR_DEVICE_REMOVED;
    case NV_ENC_ERR_NO_ENCODE_DEVICE:
    case NV_ENC_ERR_UNSUPPORTED_DEVICE: return ENC_NO_ENCODER;
    case NV_ENC_ERR_INVALID_VERSION: return ENC_OLD_LIBRARY;
    default: return ENC_NVENC(s);
    }
}

void* (*enc_nvenc_find)(const char* name);

static void* find(Enc* e, const char* name) {
    return enc_nvenc_find ? enc_nvenc_find(name) : (void*)GetProcAddress(e->dll, name);
}

static HRESULT nv_load(Enc* e, uint64_t* version) {
    CreateInstance create = (CreateInstance)find(e, "NvEncodeAPICreateInstance");
    MaxVersion most = (MaxVersion)find(e, "NvEncodeAPIGetMaxSupportedVersion");
    uint32_t v = 0;
    if (!create || !most) return ENC_NO_LIBRARY;
    if (most(&v)) return ENC_NO_LIBRARY;
    *version = (uint64_t)(v >> 4) << 48 | (uint64_t)(v & 15) << 32;
    return v < (NVENCAPI_MAJOR_VERSION << 4 | NVENCAPI_MINOR_VERSION) ? ENC_OLD_LIBRARY : S_OK;
}

/* A session, which is what there's a small number of on a GeForce for the whole computer. */
static HRESULT begin(Enc* e, Nv* n) {
    CreateInstance create = (CreateInstance)find(e, "NvEncodeAPICreateInstance");
    n->f.version = NV_ENCODE_API_FUNCTION_LIST_VER;
    NVENCSTATUS s = create(&n->f);
    if (s) return code(s);
    NV_ENC_OPEN_ENCODE_SESSION_EX_PARAMS open = {.version = NV_ENC_OPEN_ENCODE_SESSION_EX_PARAMS_VER,
                                                 .deviceType = NV_ENC_DEVICE_TYPE_DIRECTX,
                                                 .device = e->dev->dev,
                                                 .apiVersion = NVENCAPI_VERSION};
    s = n->f.nvEncOpenEncodeSessionEx(&open, &n->session);
    if (s && n->session) {
        /* The header asks for this after a failure too, if there's a session at all. */
        n->f.nvEncDestroyEncoder(n->session);
        n->session = NULL;
    }
    return code(s);
}

static int cap(Nv* n, NV_ENC_CAPS which) {
    NV_ENC_CAPS_PARAM p = {.version = NV_ENC_CAPS_PARAM_VER, .capsToQuery = which};
    int value = 0;
    return n->f.nvEncGetEncodeCaps(n->session, NV_ENC_CODEC_H264_GUID, &p, &value) ? 0 : value;
}

static HRESULT nvidia(Dev11* d) {
    IDXGIDevice* dxgi = NULL;
    IDXGIAdapter* adapter = NULL;
    DXGI_ADAPTER_DESC desc = {0};
    HRESULT hr = ID3D11Device_QueryInterface(d->dev, &IID_IDXGIDevice, (void**)&dxgi);
    if (SUCCEEDED(hr)) hr = IDXGIDevice_GetAdapter(dxgi, &adapter);
    if (SUCCEEDED(hr)) hr = IDXGIAdapter_GetDesc(adapter, &desc);
    WM_RELEASE(adapter);
    WM_RELEASE(dxgi);
    if (FAILED(hr)) return hr;
    return desc.VendorId == 0x10de ? S_OK : ENC_OTHER_GPU;
}

static HRESULT ask_all(Nv* n, EncCan* out) {
    GUID codecs[16];
    NV_ENC_BUFFER_FORMAT formats[64];
    uint32_t count = 0, found = 0;
    /* Each list's length has to be asked for first: without that the driver has given zeros. */
    NVENCSTATUS s = n->f.nvEncGetEncodeGUIDCount(n->session, &count);
    if (!s) s = n->f.nvEncGetEncodeGUIDs(n->session, codecs, 16, &count);
    if (s) return code(s);
    for (uint32_t i = 0; i < count; i++) found |= IsEqualGUID(&codecs[i], &NV_ENC_CODEC_H264_GUID);
    /* It needs events, which it has wherever there's Direct3D. */
    if (!found || !cap(n, NV_ENC_CAPS_ASYNC_ENCODE_SUPPORT)) return ENC_NO_ENCODER;
    s = n->f.nvEncGetInputFormatCount(n->session, NV_ENC_CODEC_H264_GUID, &count);
    if (!s) s = n->f.nvEncGetInputFormats(n->session, NV_ENC_CODEC_H264_GUID, formats, 64, &count);
    if (s) return code(s);
    for (uint32_t i = 0; i < count; i++) {
        if (formats[i] == NV_ENC_BUFFER_FORMAT_ARGB) out->formats |= ENC_BGRA;
        if (formats[i] == NV_ENC_BUFFER_FORMAT_NV12) out->formats |= ENC_NV12;
    }
    int modes = cap(n, NV_ENC_CAPS_SUPPORTED_RATECONTROL_MODES);
    if (modes & NV_ENC_PARAMS_RC_CBR) out->modes |= ENC_CONSTANT;
    if (modes & NV_ENC_PARAMS_RC_VBR) out->modes |= ENC_VARIABLE | ENC_QUALITY;
    GUID presets[32];
    s = n->f.nvEncGetEncodePresetCount(n->session, NV_ENC_CODEC_H264_GUID, &count);
    if (!s) s = n->f.nvEncGetEncodePresetGUIDs(n->session, NV_ENC_CODEC_H264_GUID, presets, 32, &count);
    if (s) return code(s);
    for (uint32_t i = 0; i < count; i++) {
        if (IsEqualGUID(&presets[i], &NV_ENC_PRESET_P2_GUID)) out->presets |= ENC_FAST;
        if (IsEqualGUID(&presets[i], &NV_ENC_PRESET_P4_GUID)) out->presets |= ENC_BALANCED;
        if (IsEqualGUID(&presets[i], &NV_ENC_PRESET_P6_GUID)) out->presets |= ENC_BEST;
    }
    out->min_width = (uint32_t)cap(n, NV_ENC_CAPS_WIDTH_MIN);
    out->min_height = (uint32_t)cap(n, NV_ENC_CAPS_HEIGHT_MIN);
    out->max_width = (uint32_t)cap(n, NV_ENC_CAPS_WIDTH_MAX);
    out->max_height = (uint32_t)cap(n, NV_ENC_CAPS_HEIGHT_MAX);
    out->b_frames = (uint32_t)cap(n, NV_ENC_CAPS_NUM_MAX_BFRAMES);
    /* NV_ENC_CAPS_MB_PER_SEC_MAX isn't passed on: it's 1080p at 120 frames a second on GPUs that do
     * several times that, so it would refuse what works. */
    out->bitrate = enc_level_bits((uint32_t)cap(n, NV_ENC_CAPS_LEVEL_MAX));
    return S_OK;
}

static HRESULT nv_can(Enc* e, EncCan* out) {
    HRESULT hr = enc_nvenc_find ? S_OK : nvidia(e->dev);
    if (FAILED(hr)) return hr;
    Nv* n = wm_alloc(sizeof *n);
    if (!n) return E_OUTOFMEMORY;
    hr = begin(e, n);
    if (SUCCEEDED(hr)) hr = ask_all(n, out);
    if (n->session) n->f.nvEncDestroyEncoder(n->session);
    wm_free(n);
    return hr;
}

static HRESULT configure(Enc* e, Nv* n) {
    const EncAsk* a = &e->ask;
    /* Without B-frames it's tuned to give each frame back at once. It has no B-frames in that tuning. */
    NV_ENC_TUNING_INFO tuning = a->b_frames ? NV_ENC_TUNING_INFO_HIGH_QUALITY : NV_ENC_TUNING_INFO_LOW_LATENCY;
    GUID preset = a->preset == ENC_FAST ? NV_ENC_PRESET_P2_GUID : a->preset == ENC_BALANCED ? NV_ENC_PRESET_P4_GUID : NV_ENC_PRESET_P6_GUID;
    NV_ENC_PRESET_CONFIG* p = wm_alloc(sizeof *p);
    if (!p) return E_OUTOFMEMORY;
    p->version = NV_ENC_PRESET_CONFIG_VER;
    p->presetCfg.version = NV_ENC_CONFIG_VER;
    NVENCSTATUS s = n->f.nvEncGetEncodePresetConfigEx(n->session, NV_ENC_CODEC_H264_GUID, preset, tuning, p);
    if (!s) {
        NV_ENC_CONFIG* c = &p->presetCfg;
        c->profileGUID = NV_ENC_H264_PROFILE_HIGH_GUID;
        /* Keyframes are asked for one at a time, so they're where the caller counts them. */
        c->gopLength = NVENC_INFINITE_GOPLENGTH;
        c->frameIntervalP = (int32_t)a->b_frames + 1;
        NV_ENC_RC_PARAMS* r = &c->rcParams;
        r->enableLookahead = 0;
        r->lookaheadDepth = 0;
        r->averageBitRate = (uint32_t)a->bitrate;
        r->maxBitRate = (uint32_t)(a->mode == ENC_VARIABLE ? a->peak : a->bitrate);
        r->vbvBufferSize = r->maxBitRate; /* a second of it */
        r->vbvInitialDelay = r->maxBitRate;
        if (a->mode == ENC_CONSTANT) {
            r->rateControlMode = NV_ENC_PARAMS_RC_CBR;
        } else {
            r->rateControlMode = NV_ENC_PARAMS_RC_VBR;
            r->targetQuality = a->mode == ENC_QUALITY ? (uint8_t)a->quality : 0;
        }
        NV_ENC_CONFIG_H264* h = &c->encodeCodecConfig.h264Config;
        h->idrPeriod = NVENC_INFINITE_GOPLENGTH;
        h->repeatSPSPPS = 1;
        h->useBFramesAsRef = NV_ENC_BFRAME_REF_MODE_DISABLED;
        h->enableFillerDataInsertion = 0;
        /* BGRA is turned into YUV by the encoder, with the numbers of the matrix named here (seen
         * with BT.601 and BT.709). BT.601 is what it takes when none is named, so a driver that
         * doesn't look is right too. NV12 comes as BT.709 from Texture.convert. */
        NV_ENC_CONFIG_H264_VUI_PARAMETERS* v = &h->h264VUIParameters;
        v->videoSignalTypePresentFlag = 1;
        v->videoFormat = NV_ENC_VUI_VIDEO_FORMAT_UNSPECIFIED;
        v->colourDescriptionPresentFlag = 1;
        v->colourPrimaries = NV_ENC_VUI_COLOR_PRIMARIES_BT709;
        v->transferCharacteristics = NV_ENC_VUI_TRANSFER_CHARACTERISTIC_BT709;
        v->colourMatrix = a->format == ENC_BGRA ? NV_ENC_VUI_MATRIX_COEFFS_SMPTE170M : NV_ENC_VUI_MATRIX_COEFFS_BT709;
        NV_ENC_INITIALIZE_PARAMS i = {.version = NV_ENC_INITIALIZE_PARAMS_VER,
                                      .encodeGUID = NV_ENC_CODEC_H264_GUID,
                                      .presetGUID = preset,
                                      .encodeWidth = a->width,
                                      .encodeHeight = a->height,
                                      .darWidth = a->width,
                                      .darHeight = a->height,
                                      .frameRateNum = a->rate_num,
                                      .frameRateDen = a->rate_den,
                                      .enableEncodeAsync = 1,
                                      .enablePTD = 1,
                                      .encodeConfig = c,
                                      .tuningInfo = tuning};
        s = n->f.nvEncInitializeEncoder(n->session, &i);
    }
    wm_free(p);
    return code(s);
}

static HRESULT nv_open(Enc* e) {
    Nv* n = wm_alloc(sizeof *n);
    if (!n) return E_OUTOFMEMORY;
    e->own = n;
    HRESULT hr = begin(e, n);
    if (SUCCEEDED(hr)) hr = configure(e, n);
    for (uint32_t i = 0; SUCCEEDED(hr) && i <= e->ask.slots; i++) {
        n->done[i] = CreateEventW(NULL, FALSE, FALSE, NULL);
        if (!n->done[i]) return wm_last();
        wm_count(WM_HANDLES, 1);
        NV_ENC_EVENT_PARAMS event = {.version = NV_ENC_EVENT_PARAMS_VER, .completionEvent = n->done[i]};
        hr = code(n->f.nvEncRegisterAsyncEvent(n->session, &event));
        n->registered[i] = SUCCEEDED(hr);
        if (i == e->ask.slots || FAILED(hr)) break;
        NV_ENC_CREATE_BITSTREAM_BUFFER out = {.version = NV_ENC_CREATE_BITSTREAM_BUFFER_VER};
        hr = code(n->f.nvEncCreateBitstreamBuffer(n->session, &out));
        if (FAILED(hr)) break;
        n->output[i] = out.bitstreamBuffer;
        NV_ENC_REGISTER_RESOURCE r = {.version = NV_ENC_REGISTER_RESOURCE_VER,
                                      .resourceType = NV_ENC_INPUT_RESOURCE_TYPE_DIRECTX,
                                      .width = e->ask.width,
                                      .height = e->ask.height,
                                      .resourceToRegister = e->in[i]->tex,
                                      .bufferFormat = e->ask.format == ENC_NV12 ? NV_ENC_BUFFER_FORMAT_NV12 : NV_ENC_BUFFER_FORMAT_ARGB,
                                      .bufferUsage = NV_ENC_INPUT_IMAGE};
        hr = code(n->f.nvEncRegisterResource(n->session, &r));
        if (SUCCEEDED(hr)) n->input[i] = r.registeredResource;
    }
    return hr;
}

static void unmap(Nv* n, uint32_t at) {
    if (n->mapped[at]) n->f.nvEncUnmapInputResource(n->session, n->mapped[at]);
    n->mapped[at] = NULL;
}

static HRESULT nv_put(Enc* e, uint32_t at, int key) {
    Nv* n = e->own;
    NV_ENC_MAP_INPUT_RESOURCE map = {.version = NV_ENC_MAP_INPUT_RESOURCE_VER, .registeredResource = n->input[at]};
    NVENCSTATUS s = n->f.nvEncMapInputResource(n->session, &map);
    if (s) return code(s);
    n->mapped[at] = map.mappedResource;
    uint32_t out = (n->from + n->given) % e->ask.slots;
    NV_ENC_PIC_PARAMS p = {.version = NV_ENC_PIC_PARAMS_VER,
                           .inputWidth = e->ask.width,
                           .inputHeight = e->ask.height,
                           .encodePicFlags = key ? NV_ENC_PIC_FLAG_FORCEIDR | NV_ENC_PIC_FLAG_OUTPUT_SPSPPS : 0,
                           .inputTimeStamp = e->number[at],
                           .inputBuffer = map.mappedResource,
                           .outputBitstream = n->output[out],
                           .completionEvent = n->done[out],
                           .bufferFmt = map.mappedBufferFmt,
                           .pictureStruct = NV_ENC_PIC_STRUCT_FRAME};
    s = n->f.nvEncEncodePicture(n->session, &p);
    if (s && s != NV_ENC_ERR_NEED_MORE_INPUT) {
        unmap(n, at);
        return s == NV_ENC_ERR_ENCODER_BUSY ? ENC_FULL : code(s);
    }
    n->given++;
    /* A B-frame waits for the one after it, and then both are begun. */
    if (!s) n->ready = n->given;
    return S_OK;
}

static HRESULT nv_next(Enc* e, uint32_t ms, EncOut* out) {
    Nv* n = e->own;
    if (!n->ready) return S_FALSE;
    DWORD w = WaitForSingleObject(n->done[n->from], ms);
    if (w == WAIT_TIMEOUT) return S_FALSE;
    if (w != WAIT_OBJECT_0) return wm_last();
    NV_ENC_LOCK_BITSTREAM lock = {.version = NV_ENC_LOCK_BITSTREAM_VER, .outputBitstream = n->output[n->from]};
    NVENCSTATUS s = n->f.nvEncLockBitstream(n->session, &lock);
    if (s) {
        /* It's as done as it was, for whoever waits for it next. */
        SetEvent(n->done[n->from]);
        return code(s);
    }
    n->locked = 1;
    out->data = lock.bitstreamBufferPtr;
    out->size = lock.bitstreamSizeInBytes;
    out->number = lock.outputTimeStamp;
    return S_OK;
}

static void nv_read(Enc* e) {
    Nv* n = e->own;
    n->f.nvEncUnlockBitstream(n->session, n->output[n->from]);
    n->locked = 0;
    for (uint32_t i = 0; i < e->ask.slots; i++)
        if (e->used[i] && e->number[i] == e->out.number) unmap(n, i);
    n->from = (n->from + 1) % e->ask.slots;
    n->given--;
    n->ready--;
}

static HRESULT nv_end(Enc* e) {
    Nv* n = e->own;
    /* The end of the stream before has the same event, which mustn't be taken for this one's. Its frames
     * are all out, so it's there or about to be, and until then there's no room for another. */
    if (n->told && WaitForSingleObject(n->done[e->ask.slots], 0) == WAIT_TIMEOUT && GetTickCount64() < n->told_until)
        return ENC_FULL;
    n->told = 0;
    NV_ENC_PIC_PARAMS p = {.version = NV_ENC_PIC_PARAMS_VER,
                           .encodePicFlags = NV_ENC_PIC_FLAG_EOS,
                           .completionEvent = n->done[e->ask.slots]};
    NVENCSTATUS s = n->f.nvEncEncodePicture(n->session, &p);
    if (s) return s == NV_ENC_ERR_ENCODER_BUSY ? ENC_FULL : code(s);
    n->ready = n->given;
    n->told = 1;
    n->told_until = GetTickCount64() + LATEST;
    return S_OK;
}

/* Waits until it's done with all that it has begun, and with the end if it was told of one. That comes
 * last, but it isn't always taken. */
static void finish(Enc* e, Nv* n) {
    HANDLE all[ENC_MOST_SLOTS + 1];
    DWORD count = 0;
    if (n->given && !e->ended) {
        ULONGLONG until = GetTickCount64() + LATEST;
        while (nv_end(e) == ENC_FULL && GetTickCount64() < until) enc_nap();
    }
    for (uint32_t i = 0; i < n->ready; i++) all[count++] = n->done[(n->from + i) % e->ask.slots];
    if (n->told) all[count++] = n->done[e->ask.slots];
    if (count) WaitForMultipleObjects(count, all, TRUE, LATEST);
}

static void nv_close(Enc* e) {
    Nv* n = e->own;
    if (!n) return;
    if (n->session) {
        if (n->locked) nv_read(e);
        /* What it has begun has to be done before its textures go. A GPU that's gone never says so. */
        if ((n->given || n->told) && SUCCEEDED(wm11_device_status(e->dev))) finish(e, n);
        for (uint32_t i = 0; i < e->ask.slots; i++) {
            unmap(n, i);
            if (n->input[i]) n->f.nvEncUnregisterResource(n->session, n->input[i]);
            if (n->output[i]) n->f.nvEncDestroyBitstreamBuffer(n->session, n->output[i]);
        }
        for (uint32_t i = 0; i <= e->ask.slots; i++) {
            NV_ENC_EVENT_PARAMS event = {.version = NV_ENC_EVENT_PARAMS_VER, .completionEvent = n->done[i]};
            if (n->registered[i]) n->f.nvEncUnregisterAsyncEvent(n->session, &event);
        }
        n->f.nvEncDestroyEncoder(n->session);
    }
    for (uint32_t i = 0; i <= ENC_MOST_SLOTS; i++) {
        if (!n->done[i]) continue;
        CloseHandle(n->done[i]);
        wm_count(WM_HANDLES, -1);
    }
    wm_free(n);
    e->own = NULL;
}

const EncApi enc_nvenc = {.library = L"nvEncodeAPI64.dll",
                          .load = nv_load,
                          .can = nv_can,
                          .open = nv_open,
                          .put = nv_put,
                          .next = nv_next,
                          .read = nv_read,
                          .end = nv_end,
                          .close = nv_close,
                          .waits = 1};
