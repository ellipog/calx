/* A made-up driver of AMD's behind AMF's own interfaces, for the package's C to talk to as if it were
 * amfrt64.dll. A picture is done some time after it's given, and is only looked at then, so one that was
 * drawn over too soon shows. */
#include "../fake.h"
#include "../../vendor/amf/components/VideoEncoderVCE.h"
#include "../../vendor/amf/core/Factory.h"

enum { ROOM = 3 };

typedef struct Picture {
    AMFSurface face;
    LONG refs;
    ID3D11Texture2D* tex;
    int64_t number;
    int key;
    ULONGLONG due;
} Picture;

typedef struct Packet {
    AMFBuffer face;
    LONG refs;
    uint8_t data[32];
    size_t size;
    int64_t number;
} Packet;

/* An object with nothing of its own. */
typedef struct Thing {
    const void* pVtbl;
    LONG refs;
} Thing;

typedef struct Encoder {
    AMFComponent face;
    LONG refs;
    Picture* in[ROOM];
    uint32_t count;
    int ended;
} Encoder;

static amf_uint64 version;
static DWORD picture_ms;
static int busy_for, fails, ends_badly;

/* Pictures and packets. */

static amf_long AMF_STD_CALL let_picture_go(AMFSurface* s) {
    Picture* p = (Picture*)s;
    if (--p->refs) return p->refs;
    ID3D11Texture2D_Release(p->tex);
    unmake(p);
    return 0;
}

static AMF_RESULT AMF_STD_CALL set_on_picture(AMFSurface* s, const wchar_t* name, AMFVariantStruct v) {
    Picture* p = (Picture*)s;
    if (!lstrcmpW(name, L"FrameNumber")) p->number = v.int64Value;
    if (!lstrcmpW(name, AMF_VIDEO_ENCODER_FORCE_PICTURE_TYPE)) p->key = v.int64Value == AMF_VIDEO_ENCODER_PICTURE_TYPE_IDR;
    return AMF_OK;
}

static void AMF_STD_CALL set_time(AMFSurface* s, amf_pts t) { (void)s, (void)t; }

static const AMFSurfaceVtbl picture_calls = {.Release = let_picture_go, .SetProperty = set_on_picture, .SetPts = set_time};

static amf_long AMF_STD_CALL let_packet_go(AMFBuffer* b) {
    Packet* p = (Packet*)b;
    if (--p->refs) return p->refs;
    unmake(p);
    return 0;
}

static AMF_RESULT AMF_STD_CALL packet_as(AMFBuffer* b, const AMFGuid* id, void** out) {
    (void)id;
    ((Packet*)b)->refs++;
    *out = b;
    return AMF_OK;
}

static AMF_RESULT AMF_STD_CALL of_packet(AMFBuffer* b, const wchar_t* name, AMFVariantStruct* v) {
    if (lstrcmpW(name, L"FrameNumber")) return AMF_NOT_FOUND;
    v->type = AMF_VARIANT_INT64;
    v->int64Value = ((Packet*)b)->number;
    return AMF_OK;
}

static amf_size AMF_STD_CALL packet_size(AMFBuffer* b) { return ((Packet*)b)->size; }
static void* AMF_STD_CALL packet_data(AMFBuffer* b) { return ((Packet*)b)->data; }

static const AMFBufferVtbl packet_calls = {
    .Release = let_packet_go, .QueryInterface = packet_as, .GetProperty = of_packet, .GetSize = packet_size, .GetNative = packet_data};

/* What it can do. */

static amf_long AMF_STD_CALL let_caps_go(AMFCaps* c) { return unmake(c), 0; }
static amf_long AMF_STD_CALL let_sizes_go(AMFIOCaps* c) { return unmake(c), 0; }

static void AMF_STD_CALL range(AMFIOCaps* c, amf_int32* low, amf_int32* high) {
    (void)c;
    *low = 32;
    *high = 4096;
}

static amf_int32 AMF_STD_CALL one_format(AMFIOCaps* c) { return (void)c, 1; }

static AMF_RESULT AMF_STD_CALL format_at(AMFIOCaps* c, amf_int32 i, AMF_SURFACE_FORMAT* format, amf_bool* native) {
    (void)c, (void)i;
    *format = AMF_SURFACE_BGRA;
    *native = 1;
    return AMF_OK;
}

static const AMFIOCapsVtbl size_calls = {
    .Release = let_sizes_go, .GetWidthRange = range, .GetHeightRange = range, .GetNumOfFormats = one_format, .GetFormatAt = format_at};

static AMF_RESULT AMF_STD_CALL input_caps(AMFCaps* c, AMFIOCaps** out) {
    (void)c;
    Thing* t = make(sizeof *t);
    t->pVtbl = &size_calls;
    *out = (AMFIOCaps*)t;
    return AMF_OK;
}

static AMF_RESULT AMF_STD_CALL cap_of(AMFCaps* c, const wchar_t* name, AMFVariantStruct* v) {
    (void)c;
    if (lstrcmpW(name, AMF_VIDEO_ENCODER_CAP_MAX_BITRATE)) return AMF_NOT_FOUND;
    v->type = AMF_VARIANT_INT64;
    v->int64Value = 100000000;
    return AMF_OK;
}

static const AMFCapsVtbl cap_calls = {.Release = let_caps_go, .GetProperty = cap_of, .GetInputCaps = input_caps};

/* The encoder. */

static void drop_all(Encoder* e) {
    for (uint32_t i = 0; i < e->count; i++) let_picture_go(&e->in[i]->face);
    e->count = 0;
}

static amf_long AMF_STD_CALL let_encoder_go(AMFComponent* c) {
    if (((Encoder*)c)->count) say("let go of with pictures inside: %u", ((Encoder*)c)->count);
    return unmake(c), 0;
}

static AMF_RESULT AMF_STD_CALL end_encoder(AMFComponent* c) { return drop_all((Encoder*)c), AMF_OK; }

static AMF_RESULT AMF_STD_CALL about(AMFComponent* c, const wchar_t* name, const AMFPropertyInfo** out) {
    static const AMFEnumDescriptionEntry rates[] = {{AMF_VIDEO_ENCODER_RATE_CONTROL_METHOD_CBR, L"CBR"}, {0, NULL}};
    static const AMFEnumDescriptionEntry presets[] = {{AMF_VIDEO_ENCODER_QUALITY_PRESET_BALANCED, L"Balanced"}, {0, NULL}};
    static const AMFPropertyInfo rate = {.type = AMF_VARIANT_INT64, .pEnumDescription = rates};
    static const AMFPropertyInfo preset = {.type = AMF_VARIANT_INT64, .pEnumDescription = presets};
    (void)c;
    *out = !lstrcmpW(name, AMF_VIDEO_ENCODER_RATE_CONTROL_METHOD) ? &rate
           : !lstrcmpW(name, AMF_VIDEO_ENCODER_QUALITY_PRESET)    ? &preset
                                                                   : NULL;
    return *out ? AMF_OK : AMF_NOT_FOUND;
}

/* A GPU without B-frames has none of their settings. */
static amf_bool AMF_STD_CALL knows(AMFComponent* c, const wchar_t* name) {
    (void)c;
    return lstrcmpW(name, AMF_VIDEO_ENCODER_B_PIC_PATTERN) && lstrcmpW(name, AMF_VIDEO_ENCODER_MAX_CONSECUTIVE_BPICTURES);
}

static AMF_RESULT AMF_STD_CALL set(AMFComponent* c, const wchar_t* name, AMFVariantStruct v) {
    (void)v;
    return knows(c, name) ? AMF_OK : AMF_NOT_FOUND;
}

static AMF_RESULT AMF_STD_CALL caps_of(AMFComponent* c, AMFCaps** out) {
    (void)c;
    Thing* t = make(sizeof *t);
    t->pVtbl = &cap_calls;
    *out = (AMFCaps*)t;
    return AMF_OK;
}

static AMF_RESULT AMF_STD_CALL begin(AMFComponent* c, AMF_SURFACE_FORMAT format, amf_int32 w, amf_int32 h) {
    (void)c, (void)w, (void)h;
    return format == AMF_SURFACE_BGRA ? AMF_OK : AMF_SURFACE_FORMAT_NOT_SUPPORTED;
}

static AMF_RESULT AMF_STD_CALL give(AMFComponent* c, AMFData* data) {
    Encoder* e = (Encoder*)c;
    Picture* p = (Picture*)data;
    if (fails && fails--) return AMF_FAIL;
    if (busy_for && busy_for--) return AMF_INPUT_FULL;
    if (e->ended) {
        say("given picture %u after its end", first_byte(p->tex));
        return AMF_EOF;
    }
    if (e->count == ROOM) return AMF_INPUT_FULL;
    ULONGLONG now = GetTickCount64(), after = e->count ? e->in[e->count - 1]->due : now;
    p->due = (after > now ? after : now) + picture_ms;
    p->refs++;
    e->in[e->count++] = p;
    return AMF_OK;
}

/* A GPU that's gone never says that a picture is done. */
static int gone(ID3D11Texture2D* t) {
    ID3D11Device* d = NULL;
    ID3D11Texture2D_GetDevice(t, &d);
    int is = FAILED(ID3D11Device_GetDeviceRemovedReason(d));
    ID3D11Device_Release(d);
    return is;
}

static AMF_RESULT AMF_STD_CALL take(AMFComponent* c, AMFData** out) {
    static const uint8_t first[] = {0, 0, 1, 0x67, 1, 0, 0, 1, 0x68, 1, 0, 0, 1, 0x65};
    static const uint8_t other[] = {0, 0, 1, 0x41};
    Encoder* e = (Encoder*)c;
    *out = NULL;
    if (!e->count) return e->ended ? AMF_EOF : AMF_REPEAT;
    Picture* p = e->in[0];
    if (GetTickCount64() < p->due || gone(p->tex)) return AMF_REPEAT;
    Packet* k = make(sizeof *k);
    k->face.pVtbl = &packet_calls;
    k->refs = 1;
    k->size = p->key ? sizeof first : sizeof other;
    CopyMemory(k->data, p->key ? first : other, k->size);
    k->data[k->size++] = first_byte(p->tex);
    k->number = p->number;
    let_picture_go(&p->face);
    e->count--;
    for (uint32_t i = 0; i < e->count; i++) e->in[i] = e->in[i + 1];
    *out = (AMFData*)k;
    return AMF_OK;
}

static AMF_RESULT AMF_STD_CALL drain(AMFComponent* c) {
    if (ends_badly && ends_badly--) return AMF_NOT_SUPPORTED;
    if (busy_for && busy_for--) return AMF_INPUT_FULL;
    ((Encoder*)c)->ended = 1;
    return AMF_OK;
}

static AMF_RESULT AMF_STD_CALL flush(AMFComponent* c) {
    Encoder* e = (Encoder*)c;
    if (e->count) say("flushed with pictures inside: %u", e->count);
    drop_all(e);
    e->ended = 0;
    return AMF_OK;
}

static const AMFComponentVtbl encoder_calls = {.Release = let_encoder_go,
                                               .SetProperty = set,
                                               .HasProperty = knows,
                                               .GetPropertyInfo = about,
                                               .Init = begin,
                                               .Terminate = end_encoder,
                                               .Drain = drain,
                                               .Flush = flush,
                                               .SubmitInput = give,
                                               .QueryOutput = take,
                                               .GetCaps = caps_of};

/* The library. */

static amf_long AMF_STD_CALL let_context_go(AMFContext* c) { return unmake(c), 0; }
static AMF_RESULT AMF_STD_CALL end_context(AMFContext* c) { return (void)c, AMF_OK; }
static AMF_RESULT AMF_STD_CALL on_device(AMFContext* c, void* d, AMF_DX_VERSION v) { return (void)c, (void)v, d ? AMF_OK : AMF_FAIL; }

static AMF_RESULT AMF_STD_CALL picture_of(AMFContext* c, void* tex, AMFSurface** out, AMFSurfaceObserver* o) {
    (void)c, (void)o;
    Picture* p = make(sizeof *p);
    p->face.pVtbl = &picture_calls;
    p->refs = 1;
    p->tex = tex;
    ID3D11Texture2D_AddRef(p->tex);
    *out = &p->face;
    return AMF_OK;
}

static const AMFContextVtbl context_calls = {
    .Release = let_context_go, .Terminate = end_context, .InitDX11 = on_device, .CreateSurfaceFromDX11Native = picture_of};

static AMF_RESULT AMF_STD_CALL new_context(AMFFactory* f, AMFContext** out) {
    (void)f;
    Thing* t = make(sizeof *t);
    t->pVtbl = &context_calls;
    *out = (AMFContext*)t;
    return AMF_OK;
}

static AMF_RESULT AMF_STD_CALL new_encoder(AMFFactory* f, AMFContext* c, const wchar_t* id, AMFComponent** out) {
    (void)f, (void)c;
    if (lstrcmpW(id, AMFVideoEncoderVCE_AVC)) return AMF_CODEC_NOT_SUPPORTED;
    Encoder* e = make(sizeof *e);
    e->face.pVtbl = &encoder_calls;
    *out = &e->face;
    return AMF_OK;
}

static const AMFFactoryVtbl factory_calls = {.CreateContext = new_context, .CreateComponent = new_encoder};
static AMFFactory factory = {.pVtbl = &factory_calls};

static AMF_RESULT AMF_CDECL_CALL which(amf_uint64* v) { return *v = version, AMF_OK; }
static AMF_RESULT AMF_CDECL_CALL start(amf_uint64 v, AMFFactory** out) {
    if (v > version) return AMF_NOT_SUPPORTED;
    *out = &factory;
    return AMF_OK;
}

static void* find(const char* name) { return lstrcmpA(name, AMF_INIT_FUNCTION_NAME) ? (void*)which : (void*)start; }

/* Puts this driver in the real one's place, as version 1.4.`minor`. A picture takes `ms`. */
void fake_driver(uint32_t ms, uint32_t minor) {
    enc_amf_find = find;
    picture_ms = ms;
    version = AMF_MAKE_FULL_VERSION(1, 4, minor, 0);
    busy_for = fails = ends_badly = 0;
}

/* So many of the next calls that give it a picture, or the end, find it full. */
void fake_busy(int32_t n) { busy_for = n; }
/* So many of the next ends are something it hasn't got. */
void fake_ends_badly(int32_t n) { ends_badly = n; }
/* So many of the next pictures aren't taken, with an error. */
void fake_fails(int32_t n) { fails = n; }
