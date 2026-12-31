/* AMD's encoder, through amfrt64.dll, which its driver puts in the system's folder. The headers are
 * AMD's own (vendor/amf), and their C side is used: each object is a struct whose pVtbl has its
 * functions. */
#include "encode.h"
#include "../vendor/amf/components/VideoEncoderVCE.h"
#include "../vendor/amf/core/Factory.h"

typedef struct Amd {
    AMFFactory* factory; /* the library's own, which isn't released */
    AMFContext* context;
    AMFComponent* encoder;
    AMFBuffer* packet; /* the one that's out */
    int ended;         /* it was told that nothing follows */
} Amd;

/* A frame's number, which goes from its surface to its packet. The packet's own time doesn't do: with
 * B-frames the times come out in the order the frames went in, each on another frame's packet. */
static const wchar_t number_name[] = L"FrameNumber";

static HRESULT code(AMF_RESULT r) {
    switch (r) {
    case AMF_OK: return S_OK;
    case AMF_OUT_OF_MEMORY: return E_OUTOFMEMORY;
    case AMF_NOT_SUPPORTED:
    case AMF_CODEC_NOT_SUPPORTED:
    case AMF_ENCODER_NOT_PRESENT: return ENC_NO_ENCODER;
    default: return ENC_AMF(r);
    }
}

void* (*enc_amf_find)(const char* name);

static void* find(Enc* e, const char* name) {
    return enc_amf_find ? enc_amf_find(name) : (void*)GetProcAddress(e->dll, name);
}

static HRESULT amd_load(Enc* e, uint64_t* version) {
    AMFQueryVersion_Fn ask = (AMFQueryVersion_Fn)find(e, AMF_QUERY_VERSION_FUNCTION_NAME);
    if (!ask || !find(e, AMF_INIT_FUNCTION_NAME) || ask(version)) return ENC_NO_LIBRARY;
    /* The first whose headers have all the settings used here. MaxConsecutiveBPictures came last. */
    return *version < AMF_MAKE_FULL_VERSION(1, 4, 24, 0) ? ENC_OLD_LIBRARY : S_OK;
}

static HRESULT begin(Enc* e, Amd* a) {
    AMFInit_Fn init = (AMFInit_Fn)find(e, AMF_INIT_FUNCTION_NAME);
    AMFQueryVersion_Fn ask = (AMFQueryVersion_Fn)find(e, AMF_QUERY_VERSION_FUNCTION_NAME);
    amf_uint64 has = 0;
    AMF_RESULT r = ask(&has);
    /* An older library doesn't start for a newer header, though it has all that's used of it. */
    if (!r) r = init(has < AMF_FULL_VERSION ? has : AMF_FULL_VERSION, &a->factory);
    if (!r) r = a->factory->pVtbl->CreateContext(a->factory, &a->context);
    if (!r) r = a->context->pVtbl->InitDX11(a->context, e->dev->dev, AMF_DX11_1);
    if (!r) r = a->factory->pVtbl->CreateComponent(a->factory, a->context, AMFVideoEncoderVCE_AVC, &a->encoder);
    return code(r);
}

static void finish(Amd* a) {
    if (a->packet) a->packet->pVtbl->Release(a->packet);
    if (a->encoder) {
        a->encoder->pVtbl->Terminate(a->encoder);
        a->encoder->pVtbl->Release(a->encoder);
    }
    if (a->context) {
        a->context->pVtbl->Terminate(a->context);
        a->context->pVtbl->Release(a->context);
    }
    wm_free(a);
}

/* Whether a setting has a value, by the library's own list of them. */
static int has(Amd* a, const wchar_t* name, int64_t value) {
    const AMFPropertyInfo* info = NULL;
    if (a->encoder->pVtbl->GetPropertyInfo(a->encoder, name, &info) || !info) return 0;
    if (info->pEnumDescription) {
        for (const AMFEnumDescriptionEntry* d = info->pEnumDescription; d->name; d++)
            if (d->value == value) return 1;
        return 0;
    }
    return info->type == AMF_VARIANT_INT64 && value >= info->minValue.int64Value && value <= info->maxValue.int64Value;
}

static int64_t cap(AMFCaps* c, const wchar_t* name) {
    AMFVariantStruct v = {0};
    if (c->pVtbl->GetProperty(c, name, &v)) return 0;
    return v.type == AMF_VARIANT_BOOL ? v.boolValue : v.type == AMF_VARIANT_INT64 ? v.int64Value : 0;
}

static HRESULT amd(Dev11* d) {
    IDXGIDevice* dxgi = NULL;
    IDXGIAdapter* adapter = NULL;
    DXGI_ADAPTER_DESC desc = {0};
    HRESULT hr = ID3D11Device_QueryInterface(d->dev, &IID_IDXGIDevice, (void**)&dxgi);
    if (SUCCEEDED(hr)) hr = IDXGIDevice_GetAdapter(dxgi, &adapter);
    if (SUCCEEDED(hr)) hr = IDXGIAdapter_GetDesc(adapter, &desc);
    WM_RELEASE(adapter);
    WM_RELEASE(dxgi);
    if (FAILED(hr)) return hr;
    return desc.VendorId == 0x1002 || desc.VendorId == 0x1022 ? S_OK : ENC_OTHER_GPU;
}

static HRESULT ask_all(Amd* a, EncCan* out) {
    AMFCaps* caps = NULL;
    AMFIOCaps* in = NULL;
    AMF_RESULT r = a->encoder->pVtbl->GetCaps(a->encoder, &caps);
    if (!r) r = caps->pVtbl->GetInputCaps(caps, &in);
    if (!r) {
        amf_int32 low = 0, high = 0;
        in->pVtbl->GetWidthRange(in, &low, &high);
        out->min_width = (uint32_t)low;
        out->max_width = (uint32_t)high;
        in->pVtbl->GetHeightRange(in, &low, &high);
        out->min_height = (uint32_t)low;
        out->max_height = (uint32_t)high;
        for (amf_int32 i = 0; i < in->pVtbl->GetNumOfFormats(in); i++) {
            AMF_SURFACE_FORMAT format = AMF_SURFACE_UNKNOWN;
            amf_bool native = 0;
            if (in->pVtbl->GetFormatAt(in, i, &format, &native)) continue;
            if (format == AMF_SURFACE_BGRA) out->formats |= ENC_BGRA;
            if (format == AMF_SURFACE_NV12) out->formats |= ENC_NV12;
        }
        out->bitrate = (uint64_t)cap(caps, AMF_VIDEO_ENCODER_CAP_MAX_BITRATE);
        out->pixel_rate = (uint64_t)cap(caps, AMF_VIDEO_ENCODER_CAP_MAX_THROUGHPUT) * 256;
        if (cap(caps, AMF_VIDEO_ENCODER_CAP_BFRAMES))
            while (out->b_frames < 3 && has(a, AMF_VIDEO_ENCODER_B_PIC_PATTERN, out->b_frames + 1)) out->b_frames++;
        if (has(a, AMF_VIDEO_ENCODER_RATE_CONTROL_METHOD, AMF_VIDEO_ENCODER_RATE_CONTROL_METHOD_CBR)) out->modes |= ENC_CONSTANT;
        if (has(a, AMF_VIDEO_ENCODER_RATE_CONTROL_METHOD, AMF_VIDEO_ENCODER_RATE_CONTROL_METHOD_PEAK_CONSTRAINED_VBR))
            out->modes |= ENC_VARIABLE;
        if (has(a, AMF_VIDEO_ENCODER_RATE_CONTROL_METHOD, AMF_VIDEO_ENCODER_RATE_CONTROL_METHOD_CONSTANT_QP))
            out->modes |= ENC_QUALITY;
        if (has(a, AMF_VIDEO_ENCODER_QUALITY_PRESET, AMF_VIDEO_ENCODER_QUALITY_PRESET_SPEED)) out->presets |= ENC_FAST;
        if (has(a, AMF_VIDEO_ENCODER_QUALITY_PRESET, AMF_VIDEO_ENCODER_QUALITY_PRESET_BALANCED)) out->presets |= ENC_BALANCED;
        if (has(a, AMF_VIDEO_ENCODER_QUALITY_PRESET, AMF_VIDEO_ENCODER_QUALITY_PRESET_QUALITY)) out->presets |= ENC_BEST;
    }
    if (in) in->pVtbl->Release(in);
    if (caps) caps->pVtbl->Release(caps);
    return code(r);
}

static HRESULT amd_can(Enc* e, EncCan* out) {
    HRESULT hr = enc_amf_find ? S_OK : amd(e->dev);
    if (FAILED(hr)) return hr;
    Amd* a = wm_alloc(sizeof *a);
    if (!a) return E_OUTOFMEMORY;
    hr = begin(e, a);
    if (SUCCEEDED(hr)) hr = ask_all(a, out);
    finish(a);
    return hr;
}

/* Sets `*r` when it fails, and does nothing after a failure. */
static void set(Amd* a, AMF_RESULT* r, const wchar_t* name, int64_t value) {
    AMFVariantStruct v = {.type = AMF_VARIANT_INT64, .int64Value = value};
    if (!*r) *r = a->encoder->pVtbl->SetProperty(a->encoder, name, v);
}

static void set_bool(Amd* a, AMF_RESULT* r, const wchar_t* name, int on) {
    AMFVariantStruct v = {.type = AMF_VARIANT_BOOL, .boolValue = (amf_bool)on};
    if (!*r) *r = a->encoder->pVtbl->SetProperty(a->encoder, name, v);
}

static HRESULT amd_open(Enc* e) {
    const EncAsk* s = &e->ask;
    Amd* a = wm_alloc(sizeof *a);
    if (!a) return E_OUTOFMEMORY;
    e->own = a;
    HRESULT hr = begin(e, a);
    if (FAILED(hr)) return hr;
    AMF_RESULT r = AMF_OK;
    /* The usage sets all the others, so it goes first. */
    set(a, &r, AMF_VIDEO_ENCODER_USAGE, s->b_frames ? AMF_VIDEO_ENCODER_USAGE_TRANSCODING : AMF_VIDEO_ENCODER_USAGE_LOW_LATENCY);
    set(a, &r, AMF_VIDEO_ENCODER_PROFILE, AMF_VIDEO_ENCODER_PROFILE_HIGH);
    set(a, &r, AMF_VIDEO_ENCODER_QUALITY_PRESET,
        s->preset == ENC_FAST       ? AMF_VIDEO_ENCODER_QUALITY_PRESET_SPEED
        : s->preset == ENC_BALANCED ? AMF_VIDEO_ENCODER_QUALITY_PRESET_BALANCED
                                    : AMF_VIDEO_ENCODER_QUALITY_PRESET_QUALITY);
    AMFVariantStruct rate = {.type = AMF_VARIANT_RATE, .rateValue = {s->rate_num, s->rate_den}};
    if (!r) r = a->encoder->pVtbl->SetProperty(a->encoder, AMF_VIDEO_ENCODER_FRAMERATE, rate);
    if (s->mode == ENC_QUALITY) {
        set(a, &r, AMF_VIDEO_ENCODER_RATE_CONTROL_METHOD, AMF_VIDEO_ENCODER_RATE_CONTROL_METHOD_CONSTANT_QP);
        set(a, &r, AMF_VIDEO_ENCODER_QP_I, s->quality);
        set(a, &r, AMF_VIDEO_ENCODER_QP_P, s->quality);
        if (s->b_frames) set(a, &r, AMF_VIDEO_ENCODER_QP_B, s->quality);
    } else {
        int64_t most = (int64_t)(s->mode == ENC_VARIABLE ? s->peak : s->bitrate);
        set(a, &r, AMF_VIDEO_ENCODER_RATE_CONTROL_METHOD,
            s->mode == ENC_VARIABLE ? AMF_VIDEO_ENCODER_RATE_CONTROL_METHOD_PEAK_CONSTRAINED_VBR
                                    : AMF_VIDEO_ENCODER_RATE_CONTROL_METHOD_CBR);
        set(a, &r, AMF_VIDEO_ENCODER_TARGET_BITRATE, (int64_t)s->bitrate);
        set(a, &r, AMF_VIDEO_ENCODER_PEAK_BITRATE, most);
        set(a, &r, AMF_VIDEO_ENCODER_VBV_BUFFER_SIZE, most); /* a second of it */
        set_bool(a, &r, AMF_VIDEO_ENCODER_ENFORCE_HRD, 1);
        set_bool(a, &r, AMF_VIDEO_ENCODER_FILLER_DATA_ENABLE, 0);
        /* A frame that's left out would never come back as a packet. */
        set_bool(a, &r, AMF_VIDEO_ENCODER_RATE_CONTROL_SKIP_FRAME_ENABLE, 0);
    }
    /* Keyframes are asked for one at a time, so they're where the caller counts them. */
    set(a, &r, AMF_VIDEO_ENCODER_IDR_PERIOD, 0);
    set(a, &r, AMF_VIDEO_ENCODER_HEADER_INSERTION_SPACING, 0);
    if (s->b_frames) {
        set(a, &r, AMF_VIDEO_ENCODER_MAX_CONSECUTIVE_BPICTURES, s->b_frames);
        set_bool(a, &r, AMF_VIDEO_ENCODER_B_REFERENCE_ENABLE, 0);
        set(a, &r, AMF_VIDEO_ENCODER_B_PIC_PATTERN, s->b_frames);
    } else {
        set_bool(a, &r, AMF_VIDEO_ENCODER_LOWLATENCY_MODE, 1);
        /* A GPU without B-frames may not have the setting either. */
        if (a->encoder->pVtbl->HasProperty(a->encoder, AMF_VIDEO_ENCODER_B_PIC_PATTERN)) set(a, &r, AMF_VIDEO_ENCODER_B_PIC_PATTERN, 0);
    }
    /* What Texture.convert gives, and what BGRA is turned into. */
    set_bool(a, &r, AMF_VIDEO_ENCODER_FULL_RANGE_COLOR, 0);
    set(a, &r, AMF_VIDEO_ENCODER_OUTPUT_COLOR_PROFILE, AMF_VIDEO_CONVERTER_COLOR_PROFILE_709);
    set(a, &r, AMF_VIDEO_ENCODER_OUTPUT_COLOR_PRIMARIES, AMF_COLOR_PRIMARIES_BT709);
    set(a, &r, AMF_VIDEO_ENCODER_OUTPUT_TRANSFER_CHARACTERISTIC, AMF_COLOR_TRANSFER_CHARACTERISTIC_BT709);
    if (!r)
        r = a->encoder->pVtbl->Init(a->encoder, s->format == ENC_NV12 ? AMF_SURFACE_NV12 : AMF_SURFACE_BGRA, (amf_int32)s->width,
                                    (amf_int32)s->height);
    return code(r);
}

static HRESULT amd_put(Enc* e, uint32_t at, int key) {
    Amd* a = e->own;
    AMFSurface* s = NULL;
    AMF_RESULT r = AMF_OK;
    if (a->ended) {
        /* After its end it takes nothing more until it's emptied. */
        r = a->encoder->pVtbl->Flush(a->encoder);
        a->ended = 0;
    }
    if (!r) r = a->context->pVtbl->CreateSurfaceFromDX11Native(a->context, e->in[at]->tex, &s, NULL);
    if (r) return code(r);
    s->pVtbl->SetPts(s, (amf_pts)e->number[at]);
    AMFVariantStruct type = {.type = AMF_VARIANT_INT64,
                             .int64Value = key ? AMF_VIDEO_ENCODER_PICTURE_TYPE_IDR : AMF_VIDEO_ENCODER_PICTURE_TYPE_NONE};
    AMFVariantStruct sets = {.type = AMF_VARIANT_BOOL, .boolValue = (amf_bool)(key != 0)};
    AMFVariantStruct number = {.type = AMF_VARIANT_INT64, .int64Value = (amf_int64)e->number[at]};
    r = s->pVtbl->SetProperty(s, number_name, number);
    if (!r) r = s->pVtbl->SetProperty(s, AMF_VIDEO_ENCODER_FORCE_PICTURE_TYPE, type);
    if (!r) r = s->pVtbl->SetProperty(s, AMF_VIDEO_ENCODER_INSERT_SPS, sets);
    if (!r) r = s->pVtbl->SetProperty(s, AMF_VIDEO_ENCODER_INSERT_PPS, sets);
    if (!r) r = a->encoder->pVtbl->SubmitInput(a->encoder, (AMFData*)s);
    s->pVtbl->Release(s);
    if (r == AMF_INPUT_FULL) return ENC_FULL;
    return r == AMF_NEED_MORE_INPUT ? S_OK : code(r);
}

static void amd_read(Enc* e) {
    Amd* a = e->own;
    if (a->packet) a->packet->pVtbl->Release(a->packet);
    a->packet = NULL;
}

static HRESULT amd_next(Enc* e, uint32_t ms, EncOut* out) {
    (void)ms;
    Amd* a = e->own;
    AMFData* data = NULL;
    AMF_RESULT r = a->encoder->pVtbl->QueryOutput(a->encoder, &data);
    if (r == AMF_REPEAT || r == AMF_EOF || r == AMF_NEED_MORE_INPUT || (!r && !data)) return S_FALSE;
    if (r) return code(r);
    AMFGuid buffer = IID_AMFBuffer();
    r = data->pVtbl->QueryInterface(data, &buffer, (void**)&a->packet);
    data->pVtbl->Release(data);
    AMFVariantStruct number = {0};
    if (!r) r = a->packet->pVtbl->GetProperty(a->packet, number_name, &number);
    if (r) {
        amd_read(e);
        return code(r);
    }
    out->data = a->packet->pVtbl->GetNative(a->packet);
    out->size = a->packet->pVtbl->GetSize(a->packet);
    out->number = (uint64_t)number.int64Value;
    return S_OK;
}

static HRESULT amd_end(Enc* e) {
    Amd* a = e->own;
    AMF_RESULT r = a->encoder->pVtbl->Drain(a->encoder);
    if (r == AMF_INPUT_FULL) return ENC_FULL;
    a->ended = 1;
    return code(r);
}

static void amd_close(Enc* e) {
    if (e->own) finish(e->own);
    e->own = NULL;
}

const EncApi enc_amf = {.library = L"amfrt64.dll",
                        .load = amd_load,
                        .can = amd_can,
                        .open = amd_open,
                        .put = amd_put,
                        .next = amd_next,
                        .read = amd_read,
                        .end = amd_end,
                        .close = amd_close};
