/* A made-up mfplat.dll with one driver's encoder in it, for the package's C to talk to on a computer that
 * may have no Media Foundation. The encoder answers with events and is strict about when it's given a
 * picture. One is done some time after it's given, and is only looked at then. A stream's end is told of
 * some time after its last packet. */
#include "../fake.h"
#include <mfapi.h>
#include <mferror.h>
#include <mfidl.h>
#include <mftransform.h>
#include <icodecapi.h>
/* Last: the Windows SDK's needs the macros of the others. */
#include <codecapi.h>

static const GUID force_key = {STATIC_CODECAPI_AVEncVideoForceKeyFrame};

enum { ROOM = 3, EVENTS = 256 };

/* Whatever else there is: attributes, types, events, the device's manager. */
typedef struct Thing {
    const void* calls;
    LONG refs;
    MediaEventType kind;
} Thing;

typedef struct Buffer {
    IMFMediaBuffer face;
    IMF2DBuffer flat;
    LONG refs;
    ID3D11Texture2D* tex;
    uint8_t data[32];
    DWORD size;
    int locked;
} Buffer;

typedef struct Sample {
    IMFSample face;
    LONG refs;
    Buffer* buffer;
    LONGLONG time;
} Sample;

typedef struct Picture {
    ID3D11Texture2D* tex;
    LONGLONG time;
    int key, told;
    ULONGLONG due;
} Picture;

static struct Encoder {
    IMFTransform face;
    IMFMediaEventGenerator events;
    ICodecAPI codec;
    LONG refs;
    ID3D11Device* device;
    MediaEventType queue[EVENTS];
    uint32_t from, to;
    Picture in[ROOM];
    uint32_t count;
    int asked; /* pictures it wants and hasn't got */
    int streaming, draining, key, changed;
    ULONGLONG drained;
} encoder;

static DWORD picture_ms, end_ms;
static int fails, running;

static HRESULT STDMETHODCALLTYPE let_go(Thing* t) {
    if (--t->refs) return t->refs;
    unmake(t);
    return 0;
}

static Thing* thing(const void* calls) {
    Thing* t = make(sizeof *t);
    t->calls = calls;
    t->refs = 1;
    return t;
}

/* Attributes and types: what's set isn't looked at. */

static HRESULT STDMETHODCALLTYPE set_blob(void* t, REFGUID k, const UINT8* p, UINT32 n) { return (void)t, (void)k, (void)p, (void)n, S_OK; }
static HRESULT STDMETHODCALLTYPE set_32(void* t, REFGUID k, UINT32 v) { return (void)t, (void)k, (void)v, S_OK; }
static HRESULT STDMETHODCALLTYPE set_64(void* t, REFGUID k, UINT64 v) { return (void)t, (void)k, (void)v, S_OK; }
static HRESULT STDMETHODCALLTYPE set_guid(void* t, REFGUID k, REFGUID v) { return (void)t, (void)k, (void)v, S_OK; }

/* The parameter sets, which its keyframes don't have. */
static HRESULT STDMETHODCALLTYPE header(void* t, REFGUID k, UINT8* out, UINT32 room, UINT32* n) {
    static const uint8_t sets[] = {0, 0, 1, 0x67, 1, 0, 0, 1, 0x68, 1};
    (void)t, (void)k;
    if (room < sizeof sets) return E_NOT_SUFFICIENT_BUFFER;
    CopyMemory(out, sets, sizeof sets);
    *n = sizeof sets;
    return S_OK;
}

static const IMFAttributesVtbl attribute_calls = {.Release = (void*)let_go, .SetBlob = (void*)set_blob, .SetUINT32 = (void*)set_32};
static const IMFMediaTypeVtbl type_calls = {.Release = (void*)let_go,
                                            .SetGUID = (void*)set_guid,
                                            .SetUINT32 = (void*)set_32,
                                            .SetUINT64 = (void*)set_64,
                                            .GetBlob = (void*)header};

static HRESULT STDMETHODCALLTYPE event_kind(Thing* t, MediaEventType* kind) { return *kind = t->kind, S_OK; }
static HRESULT STDMETHODCALLTYPE event_status(Thing* t, HRESULT* said) { return (void)t, *said = S_OK, S_OK; }
static const IMFMediaEventVtbl event_calls = {.Release = (void*)let_go, .GetType = (void*)event_kind, .GetStatus = (void*)event_status};

/* Buffers and samples. */

static Buffer* flat_one(IMF2DBuffer* b) { return CONTAINING_RECORD(b, Buffer, flat); }

static ULONG STDMETHODCALLTYPE let_buffer_go(IMFMediaBuffer* b) {
    Buffer* p = (Buffer*)b;
    if (--p->refs) return (ULONG)p->refs;
    if (p->locked) say("let go of a locked packet");
    if (p->tex) ID3D11Texture2D_Release(p->tex);
    unmake(p);
    return 0;
}

static ULONG STDMETHODCALLTYPE let_flat_go(IMF2DBuffer* b) { return let_buffer_go(&flat_one(b)->face); }

static HRESULT STDMETHODCALLTYPE buffer_as(IMFMediaBuffer* b, REFIID id, void** out) {
    if (!IsEqualGUID(id, &IID_IMF2DBuffer)) return E_NOINTERFACE;
    ((Buffer*)b)->refs++;
    *out = &((Buffer*)b)->flat;
    return S_OK;
}

static HRESULT STDMETHODCALLTYPE set_length(IMFMediaBuffer* b, DWORD n) { return ((Buffer*)b)->size = n, S_OK; }
static HRESULT STDMETHODCALLTYPE flat_length(IMF2DBuffer* b, DWORD* n) { return (void)b, *n = 6144, S_OK; }

static HRESULT STDMETHODCALLTYPE lock(IMFMediaBuffer* b, BYTE** p, DWORD* most, DWORD* n) {
    (void)most;
    ((Buffer*)b)->locked++;
    *p = ((Buffer*)b)->data;
    *n = ((Buffer*)b)->size;
    return S_OK;
}

static HRESULT STDMETHODCALLTYPE unlock(IMFMediaBuffer* b) { return ((Buffer*)b)->locked--, S_OK; }

static const IMFMediaBufferVtbl buffer_calls = {
    .Release = let_buffer_go, .QueryInterface = buffer_as, .SetCurrentLength = set_length, .Lock = lock, .Unlock = unlock};
static const IMF2DBufferVtbl flat_calls = {.Release = let_flat_go, .GetContiguousLength = flat_length};

static Buffer* new_buffer(void) {
    Buffer* b = make(sizeof *b);
    b->face.lpVtbl = (IMFMediaBufferVtbl*)&buffer_calls;
    b->flat.lpVtbl = (IMF2DBufferVtbl*)&flat_calls;
    b->refs = 1;
    return b;
}

static ULONG STDMETHODCALLTYPE let_sample_go(IMFSample* s) {
    Sample* p = (Sample*)s;
    if (--p->refs) return (ULONG)p->refs;
    if (p->buffer) let_buffer_go(&p->buffer->face);
    unmake(p);
    return 0;
}

static HRESULT STDMETHODCALLTYPE add_buffer(IMFSample* s, IMFMediaBuffer* b) {
    ((Buffer*)b)->refs++;
    ((Sample*)s)->buffer = (Buffer*)b;
    return S_OK;
}

static HRESULT STDMETHODCALLTYPE set_time(IMFSample* s, LONGLONG t) { return ((Sample*)s)->time = t, S_OK; }
static HRESULT STDMETHODCALLTYPE get_time(IMFSample* s, LONGLONG* t) { return *t = ((Sample*)s)->time, S_OK; }
static HRESULT STDMETHODCALLTYPE set_span(IMFSample* s, LONGLONG t) { return (void)s, (void)t, S_OK; }

static HRESULT STDMETHODCALLTYPE whole(IMFSample* s, IMFMediaBuffer** out) {
    Buffer* b = ((Sample*)s)->buffer;
    b->refs++;
    *out = &b->face;
    return S_OK;
}

static const IMFSampleVtbl sample_calls = {.Release = let_sample_go,
                                           .AddBuffer = add_buffer,
                                           .SetSampleTime = set_time,
                                           .GetSampleTime = get_time,
                                           .SetSampleDuration = set_span,
                                           .ConvertToContiguousBuffer = whole};

static HRESULT WINAPI new_sample(IMFSample** out) {
    Sample* s = make(sizeof *s);
    s->face.lpVtbl = (IMFSampleVtbl*)&sample_calls;
    s->refs = 1;
    *out = &s->face;
    return S_OK;
}

/* The encoder. */

static struct Encoder* const e = &encoder;

/* A GPU that's gone says nothing more. */
static int gone(void) { return e->device && FAILED(ID3D11Device_GetDeviceRemovedReason(e->device)); }

static void tell(MediaEventType kind) { e->queue[e->to++ % EVENTS] = kind; }

static void drop_first(void) {
    ID3D11Texture2D_Release(e->in[0].tex);
    e->count--;
    for (uint32_t i = 0; i < e->count; i++) e->in[i] = e->in[i + 1];
}

static ULONG STDMETHODCALLTYPE let_one_go(void* any) {
    (void)any;
    return (ULONG)--e->refs;
}

static HRESULT STDMETHODCALLTYPE encoder_as(IMFTransform* t, REFIID id, void** out) {
    (void)t;
    if (IsEqualGUID(id, &IID_IMFMediaEventGenerator)) *out = &e->events;
    else if (IsEqualGUID(id, &IID_ICodecAPI)) *out = &e->codec;
    else return E_NOINTERFACE;
    e->refs++;
    return S_OK;
}

static HRESULT STDMETHODCALLTYPE its_attributes(IMFTransform* t, IMFAttributes** out) {
    (void)t;
    *out = (IMFAttributes*)thing(&attribute_calls);
    return S_OK;
}

static HRESULT STDMETHODCALLTYPE message(IMFTransform* t, MFT_MESSAGE_TYPE m, ULONG_PTR p) {
    (void)t, (void)p;
    if (m == MFT_MESSAGE_NOTIFY_START_OF_STREAM) {
        if (e->draining) say("a stream started before the last one's end");
        e->streaming = 1;
        e->key = 0;
        for (e->asked = 0; e->asked < ROOM; e->asked++) tell(METransformNeedInput);
    }
    if (m == MFT_MESSAGE_COMMAND_DRAIN) {
        if (e->draining) say("told of the end twice");
        e->draining = 1;
        e->streaming = 0;
        e->drained = GetTickCount64() + end_ms;
    }
    if (m == MFT_MESSAGE_COMMAND_FLUSH)
        while (e->count) drop_first();
    return S_OK;
}

static HRESULT STDMETHODCALLTYPE set_type(IMFTransform* t, DWORD id, IMFMediaType* type, DWORD flags) {
    return (void)t, (void)id, (void)type, (void)flags, S_OK;
}

static HRESULT STDMETHODCALLTYPE type_now(IMFTransform* t, DWORD id, IMFMediaType** out) {
    (void)t, (void)id;
    *out = (IMFMediaType*)thing(&type_calls);
    return S_OK;
}

static HRESULT STDMETHODCALLTYPE type_at(IMFTransform* t, DWORD id, DWORD i, IMFMediaType** out) { return (void)i, type_now(t, id, out); }

static HRESULT STDMETHODCALLTYPE give(IMFTransform* t, DWORD id, IMFSample* s, DWORD flags) {
    (void)t, (void)id, (void)flags;
    Sample* p = (Sample*)s;
    if (fails && fails--) return E_FAIL;
    if (!e->streaming || !e->asked) {
        say("given a picture %s", e->streaming ? "it didn't ask for" : "outside a stream");
        return MF_E_NOTACCEPTING;
    }
    e->asked--;
    ULONGLONG now = GetTickCount64(), after = e->count ? e->in[e->count - 1].due : now;
    e->in[e->count++] =
        (Picture){.tex = p->buffer->tex, .time = p->time, .key = e->key, .due = (after > now ? after : now) + picture_ms};
    ID3D11Texture2D_AddRef(p->buffer->tex);
    e->key = 0;
    return S_OK;
}

static HRESULT STDMETHODCALLTYPE take(IMFTransform* t, DWORD flags, DWORD n, MFT_OUTPUT_DATA_BUFFER* out, DWORD* status) {
    static const uint8_t first[] = {0, 0, 1, 0x65};
    static const uint8_t other[] = {0, 0, 1, 0x41};
    (void)t, (void)flags, (void)n, (void)status;
    if (!e->count || !e->in[0].told) {
        say("asked for a packet that isn't there");
        return E_UNEXPECTED;
    }
    if (!e->changed) {
        /* The first time it only says that its header is known. */
        e->changed = 1;
        tell(METransformHaveOutput);
        return MF_E_TRANSFORM_STREAM_CHANGE;
    }
    IMFSample* s = NULL;
    new_sample(&s);
    Buffer* b = new_buffer();
    CopyMemory(b->data, e->in[0].key ? first : other, sizeof first);
    b->data[sizeof first] = first_byte(e->in[0].tex);
    b->size = sizeof first + 1;
    ((Sample*)s)->buffer = b;
    ((Sample*)s)->time = e->in[0].time;
    drop_first();
    out->pSample = s;
    if (e->streaming) {
        e->asked++;
        tell(METransformNeedInput);
    }
    if (e->draining && !e->count) e->drained = GetTickCount64() + end_ms;
    return S_OK;
}

static HRESULT STDMETHODCALLTYPE next_event(IMFMediaEventGenerator* g, DWORD flags, IMFMediaEvent** out) {
    (void)g, (void)flags;
    if (gone()) return MF_E_NO_EVENTS_AVAILABLE;
    ULONGLONG now = GetTickCount64();
    for (uint32_t i = 0; i < e->count; i++) {
        if (e->in[i].told || now < e->in[i].due) continue;
        e->in[i].told = 1;
        tell(METransformHaveOutput);
    }
    if (e->draining && !e->count && now >= e->drained) {
        e->draining = 0;
        tell(METransformDrainComplete);
    }
    if (e->from == e->to) return MF_E_NO_EVENTS_AVAILABLE;
    Thing* t = thing(&event_calls);
    t->kind = e->queue[e->from++ % EVENTS];
    *out = (IMFMediaEvent*)t;
    return S_OK;
}

static HRESULT STDMETHODCALLTYPE has_setting(ICodecAPI* c, const GUID* what) { return (void)c, (void)what, S_OK; }

static HRESULT STDMETHODCALLTYPE set_setting(ICodecAPI* c, const GUID* what, VARIANT* v) {
    (void)c;
    if (IsEqualGUID(what, &force_key)) e->key = v->ulVal != 0;
    return S_OK;
}

static const IMFTransformVtbl transform_calls = {.QueryInterface = encoder_as,
                                                 .Release = (void*)let_one_go,
                                                 .GetAttributes = its_attributes,
                                                 .ProcessMessage = message,
                                                 .SetInputType = set_type,
                                                 .SetOutputType = set_type,
                                                 .GetOutputCurrentType = type_now,
                                                 .GetOutputAvailableType = type_at,
                                                 .ProcessInput = give,
                                                 .ProcessOutput = take};
static const IMFMediaEventGeneratorVtbl generator_calls = {.Release = (void*)let_one_go, .GetEvent = next_event};
static const ICodecAPIVtbl codec_calls = {.Release = (void*)let_one_go, .IsSupported = has_setting, .SetValue = set_setting};

/* What finds it. */

static ULONG STDMETHODCALLTYPE hold(Thing* t) { return (ULONG)++t->refs; }

static HRESULT STDMETHODCALLTYPE activate(Thing* t, REFIID id, void** out) {
    (void)t, (void)id;
    if (e->refs) say("a second one while there's a first");
    ZeroMemory(e, sizeof *e);
    e->face.lpVtbl = (IMFTransformVtbl*)&transform_calls;
    e->events.lpVtbl = (IMFMediaEventGeneratorVtbl*)&generator_calls;
    e->codec.lpVtbl = (ICodecAPIVtbl*)&codec_calls;
    e->refs = 1;
    *out = &e->face;
    return S_OK;
}

static HRESULT STDMETHODCALLTYPE shut_down(Thing* t) {
    (void)t;
    if (!gone() && (e->count || e->draining || e->streaming)) say("shut down at work, with pictures inside: %u", e->count);
    while (e->count) drop_first();
    if (e->device) ID3D11Device_Release(e->device);
    e->device = NULL;
    return S_OK;
}

static const IMFActivateVtbl maker_calls = {
    .AddRef = (void*)hold, .Release = (void*)let_go, .ActivateObject = (void*)activate, .ShutdownObject = (void*)shut_down};

static HRESULT STDMETHODCALLTYPE on_device(Thing* t, IUnknown* d, UINT token) {
    (void)t, (void)token;
    e->device = (ID3D11Device*)d;
    ID3D11Device_AddRef(e->device);
    return S_OK;
}

static const IMFDXGIDeviceManagerVtbl manager_calls = {.Release = (void*)let_go, .ResetDevice = (void*)on_device};

static HRESULT WINAPI start(ULONG version, DWORD flags) { return (void)version, (void)flags, running++, S_OK; }
static HRESULT WINAPI stop(void) { return running--, S_OK; }

static HRESULT WINAPI list(GUID category, UINT32 flags, const MFT_REGISTER_TYPE_INFO* in, const MFT_REGISTER_TYPE_INFO* out,
                           IMFAttributes* where, IMFActivate*** found, UINT32* count) {
    (void)category, (void)flags, (void)in, (void)out, (void)where;
    *found = CoTaskMemAlloc(sizeof **found);
    **found = (IMFActivate*)thing(&maker_calls);
    *count = 1;
    return S_OK;
}

static HRESULT WINAPI new_attributes(IMFAttributes** out, UINT32 n) {
    (void)n;
    *out = (IMFAttributes*)thing(&attribute_calls);
    return S_OK;
}

static HRESULT WINAPI new_type(IMFMediaType** out) {
    *out = (IMFMediaType*)thing(&type_calls);
    return S_OK;
}

static HRESULT WINAPI buffer_of(REFIID id, IUnknown* tex, UINT sub, BOOL up, IMFMediaBuffer** out) {
    (void)id, (void)sub, (void)up;
    Buffer* b = new_buffer();
    b->tex = (ID3D11Texture2D*)tex;
    ID3D11Texture2D_AddRef(b->tex);
    *out = &b->face;
    return S_OK;
}

static HRESULT WINAPI new_manager(UINT* token, IMFDXGIDeviceManager** out) {
    *token = 1;
    *out = (IMFDXGIDeviceManager*)thing(&manager_calls);
    return S_OK;
}

static void* find(const char* name) {
    static const struct {
        const char* name;
        void* call;
    } calls[] = {{"MFStartup", (void*)start},
                 {"MFShutdown", (void*)stop},
                 {"MFTEnum2", (void*)list},
                 {"MFCreateAttributes", (void*)new_attributes},
                 {"MFCreateMediaType", (void*)new_type},
                 {"MFCreateSample", (void*)new_sample},
                 {"MFCreateDXGISurfaceBuffer", (void*)buffer_of},
                 {"MFCreateDXGIDeviceManager", (void*)new_manager}};
    for (size_t i = 0; i < sizeof calls / sizeof *calls; i++)
        if (!lstrcmpA(name, calls[i].name)) return calls[i].call;
    return NULL;
}

/* Puts this in the real one's place. A picture takes `ms`, and the end of a stream `end`. */
void fake_driver(uint32_t ms, uint32_t end) {
    enc_mf_find = find;
    picture_ms = ms;
    end_ms = end;
    fails = 0;
}

/* So many of the next pictures aren't taken, with an error. */
void fake_fails(int32_t n) { fails = n; }

/* How often it was started and not stopped, and what still holds the encoder. */
int32_t fake_running(void) { return running + e->refs; }
