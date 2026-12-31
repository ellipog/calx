/* A made-up driver of NVIDIA's behind nvEncodeAPI's own functions, for the package's C to talk to as if
 * it were the one in nvEncodeAPI64.dll. Its GPU is a thread that takes a while for each picture and
 * then sets its event. It writes down each picture it's given, by the first byte of it, and whatever
 * is taken away while the GPU still uses it. */
#include "../../c/encode.h"
#include "../../vendor/nvenc/nvEncodeAPI.h"
#include <stdarg.h>

typedef struct Out {
    uint8_t data[32];
    uint32_t size;
    uint64_t number;
} Out;

/* A picture for the GPU, or the end of the stream, which has no `in`. */
typedef struct Job {
    void* in;
    Out* out;
    HANDLE done;
    uint64_t number;
    uint8_t grey;
    int key, busy;
} Job;

enum { JOBS = 256 };

static SRWLOCK lock = SRWLOCK_INIT;
static CONDITION_VARIABLE more = CONDITION_VARIABLE_INIT;
static Job jobs[JOBS];
static uint32_t given, finished;
static Job kept[ENC_MOST_SLOTS]; /* pictures it wants the ones after of first */
static uint32_t keeps, in_kept;
static uint32_t most_between, apart = 1; /* B-frames it can do, and pictures from one P-frame to the next */
static DWORD picture_ms, end_ms;
static int running, busy_for, fails_to_map, fails_to_lock, sessions;
static char text[8192];
static size_t used;

static void say(const char* format, ...) {
    char line[512];
    va_list args;
    va_start(args, format);
    int n = wvsprintfA(line, format, args);
    va_end(args);
    if (used + (size_t)n + 1 > sizeof text) return;
    CopyMemory(text + used, line, (size_t)n);
    used += (size_t)n;
    text[used++] = '\n';
}

static DWORD WINAPI gpu(void* unused) {
    (void)unused;
    AcquireSRWLockExclusive(&lock);
    for (;;) {
        while (finished == given) SleepConditionVariableSRW(&more, &lock, INFINITE, 0);
        Job* j = &jobs[finished % JOBS];
        DWORD ms = j->in ? picture_ms : end_ms;
        ReleaseSRWLockExclusive(&lock);
        Sleep(ms);
        AcquireSRWLockExclusive(&lock);
        if (j->out) {
            static const uint8_t first[] = {0, 0, 1, 0x67, 1, 0, 0, 1, 0x68, 1, 0, 0, 1, 0x65};
            static const uint8_t other[] = {0, 0, 1, 0x41};
            Out* o = j->out;
            o->size = j->key ? sizeof first : sizeof other;
            CopyMemory(o->data, j->key ? first : other, o->size);
            o->data[o->size++] = j->grey;
            o->number = j->number;
        }
        j->busy = 0;
        SetEvent(j->done);
        finished++;
    }
}

/* Writes it down if the GPU still uses `p`. */
static void taken(const char* what, const void* p) {
    AcquireSRWLockExclusive(&lock);
    for (int i = 0; i < JOBS; i++)
        if (jobs[i].busy && (jobs[i].in == p || jobs[i].out == p || jobs[i].done == p))
            say("%s of picture %u while it's encoded", what, jobs[i].grey);
    ReleaseSRWLockExclusive(&lock);
}

static uint8_t first_byte(ID3D11Texture2D* t) {
    ID3D11Texture2D* copy = NULL;
    ID3D11Device* d = NULL;
    ID3D11DeviceContext* x = NULL;
    D3D11_TEXTURE2D_DESC desc;
    D3D11_MAPPED_SUBRESOURCE at;
    uint8_t out = 0;
    ID3D11Texture2D_GetDesc(t, &desc);
    desc.Usage = D3D11_USAGE_STAGING;
    desc.BindFlags = desc.MiscFlags = 0;
    desc.CPUAccessFlags = D3D11_CPU_ACCESS_READ;
    ID3D11Texture2D_GetDevice(t, &d);
    ID3D11Device_GetImmediateContext(d, &x);
    if (SUCCEEDED(ID3D11Device_CreateTexture2D(d, &desc, NULL, &copy))) {
        ID3D11DeviceContext_CopyResource(x, (ID3D11Resource*)copy, (ID3D11Resource*)t);
        if (SUCCEEDED(ID3D11DeviceContext_Map(x, (ID3D11Resource*)copy, 0, D3D11_MAP_READ, 0, &at))) {
            out = *(const uint8_t*)at.pData;
            ID3D11DeviceContext_Unmap(x, (ID3D11Resource*)copy, 0);
        }
        ID3D11Texture2D_Release(copy);
    }
    ID3D11DeviceContext_Release(x);
    ID3D11Device_Release(d);
    return out;
}

/* The driver's functions. */

static NVENCSTATUS NVENCAPI open_session(NV_ENC_OPEN_ENCODE_SESSION_EX_PARAMS* p, void** out) {
    (void)p;
    sessions++;
    *out = jobs;
    return NV_ENC_SUCCESS;
}

/* Whoever set an event of one that's gone could set another's, whose handle has the same number. */
static NVENCSTATUS NVENCAPI destroy(void* s) {
    (void)s;
    AcquireSRWLockExclusive(&lock);
    if (finished != given) say("ended with events still to come: %u", given - finished);
    if (in_kept) say("ended with pictures never begun: %u", in_kept);
    in_kept = 0;
    ReleaseSRWLockExclusive(&lock);
    sessions--;
    return NV_ENC_SUCCESS;
}

static NVENCSTATUS NVENCAPI one(void* s, uint32_t* n) { return (void)s, *n = 1, NV_ENC_SUCCESS; }
static NVENCSTATUS NVENCAPI one_of(void* s, GUID codec, uint32_t* n) { return (void)s, (void)codec, *n = 1, NV_ENC_SUCCESS; }

static NVENCSTATUS NVENCAPI codecs(void* s, GUID* out, uint32_t room, uint32_t* n) {
    (void)s, (void)room;
    *out = NV_ENC_CODEC_H264_GUID;
    *n = 1;
    return NV_ENC_SUCCESS;
}

static NVENCSTATUS NVENCAPI formats(void* s, GUID codec, NV_ENC_BUFFER_FORMAT* out, uint32_t room, uint32_t* n) {
    (void)s, (void)codec, (void)room;
    *out = NV_ENC_BUFFER_FORMAT_ARGB;
    *n = 1;
    return NV_ENC_SUCCESS;
}

static NVENCSTATUS NVENCAPI presets(void* s, GUID codec, GUID* out, uint32_t room, uint32_t* n) {
    (void)s, (void)codec, (void)room;
    *out = NV_ENC_PRESET_P4_GUID;
    *n = 1;
    return NV_ENC_SUCCESS;
}

static NVENCSTATUS NVENCAPI preset(void* s, GUID codec, GUID which, NV_ENC_TUNING_INFO tuning, NV_ENC_PRESET_CONFIG* out) {
    (void)s, (void)codec, (void)which, (void)tuning, (void)out;
    return NV_ENC_SUCCESS;
}

static NVENCSTATUS NVENCAPI caps(void* s, GUID codec, NV_ENC_CAPS_PARAM* p, int* out) {
    (void)s, (void)codec;
    switch (p->capsToQuery) {
        case NV_ENC_CAPS_ASYNC_ENCODE_SUPPORT: *out = 1; break;
        case NV_ENC_CAPS_SUPPORTED_RATECONTROL_MODES: *out = NV_ENC_PARAMS_RC_CBR; break;
        case NV_ENC_CAPS_WIDTH_MIN:
        case NV_ENC_CAPS_HEIGHT_MIN: *out = 32; break;
        case NV_ENC_CAPS_WIDTH_MAX:
        case NV_ENC_CAPS_HEIGHT_MAX: *out = 4096; break;
        case NV_ENC_CAPS_LEVEL_MAX: *out = 62; break;
        case NV_ENC_CAPS_NUM_MAX_BFRAMES: *out = (int)most_between; break;
        default: *out = 0;
    }
    return NV_ENC_SUCCESS;
}

static NVENCSTATUS NVENCAPI initialize(void* s, NV_ENC_INITIALIZE_PARAMS* p) {
    (void)s;
    apart = (uint32_t)p->encodeConfig->frameIntervalP;
    return NV_ENC_SUCCESS;
}

static NVENCSTATUS NVENCAPI register_event(void* s, NV_ENC_EVENT_PARAMS* p) { return (void)s, (void)p, NV_ENC_SUCCESS; }

static NVENCSTATUS NVENCAPI unregister_event(void* s, NV_ENC_EVENT_PARAMS* p) {
    (void)s;
    taken("unregistered the event", p->completionEvent);
    return NV_ENC_SUCCESS;
}

static NVENCSTATUS NVENCAPI create_output(void* s, NV_ENC_CREATE_BITSTREAM_BUFFER* p) {
    (void)s;
    p->bitstreamBuffer = HeapAlloc(GetProcessHeap(), HEAP_ZERO_MEMORY, sizeof(Out));
    return p->bitstreamBuffer ? NV_ENC_SUCCESS : NV_ENC_ERR_OUT_OF_MEMORY;
}

/* It isn't freed: a GPU that still writes there would fall over, and not be written down. */
static NVENCSTATUS NVENCAPI destroy_output(void* s, NV_ENC_OUTPUT_PTR p) {
    (void)s;
    taken("destroyed the output", p);
    return NV_ENC_SUCCESS;
}

static NVENCSTATUS NVENCAPI register_input(void* s, NV_ENC_REGISTER_RESOURCE* p) {
    (void)s;
    p->registeredResource = p->resourceToRegister;
    return NV_ENC_SUCCESS;
}

static NVENCSTATUS NVENCAPI unregister_input(void* s, NV_ENC_REGISTERED_PTR p) {
    (void)s;
    taken("unregistered the texture", p);
    return NV_ENC_SUCCESS;
}

static NVENCSTATUS NVENCAPI map(void* s, NV_ENC_MAP_INPUT_RESOURCE* p) {
    (void)s;
    if (fails_to_map && fails_to_map--) return NV_ENC_ERR_MAP_FAILED;
    p->mappedResource = p->registeredResource;
    p->mappedBufferFmt = NV_ENC_BUFFER_FORMAT_ARGB;
    return NV_ENC_SUCCESS;
}

static NVENCSTATUS NVENCAPI unmap(void* s, NV_ENC_INPUT_PTR p) {
    (void)s;
    taken("unmapped the texture", p);
    return NV_ENC_SUCCESS;
}

/* Begins what it kept, the last of each group before the B-frames that need it. The packets go to the
 * outputs in the order those were given, so a picture's own output isn't always where its packet is. */
static void begin_kept(void) {
    for (uint32_t from = 0; from < in_kept; from += apart) {
        uint32_t n = in_kept - from < apart ? in_kept - from : apart;
        for (uint32_t i = 0; i < n; i++) {
            Job j = kept[from + (i ? i - 1 : n - 1)];
            j.out = kept[from + i].out;
            j.done = kept[from + i].done;
            jobs[given++ % JOBS] = j;
        }
    }
    in_kept = 0;
}

static NVENCSTATUS NVENCAPI encode(void* s, NV_ENC_PIC_PARAMS* p) {
    (void)s;
    if (busy_for && busy_for--) return NV_ENC_ERR_ENCODER_BUSY;
    if (!running) {
        running = 1;
        CloseHandle(CreateThread(NULL, 0, gpu, NULL, 0, NULL));
    }
    Job j = {.done = p->completionEvent, .busy = 1};
    if (!(p->encodePicFlags & NV_ENC_PIC_FLAG_EOS)) {
        j.in = p->inputBuffer;
        j.out = p->outputBitstream;
        j.number = p->inputTimeStamp;
        j.key = (p->encodePicFlags & NV_ENC_PIC_FLAG_FORCEIDR) != 0;
        j.grey = first_byte(p->inputBuffer);
    }
    if (j.in && !j.key && (keeps || in_kept + 1 < apart)) {
        kept[in_kept++] = j;
        return NV_ENC_ERR_NEED_MORE_INPUT;
    }
    AcquireSRWLockExclusive(&lock);
    /* The end of a stream has nothing that may not go. */
    if (!j.in) j.busy = 0;
    if (j.in && !j.key) {
        kept[in_kept++] = j;
        begin_kept();
    } else {
        begin_kept();
        jobs[given++ % JOBS] = j;
    }
    ReleaseSRWLockExclusive(&lock);
    WakeConditionVariable(&more);
    return NV_ENC_SUCCESS;
}

static NVENCSTATUS NVENCAPI lock_output(void* s, NV_ENC_LOCK_BITSTREAM* p) {
    (void)s;
    if (fails_to_lock && fails_to_lock--) return NV_ENC_ERR_LOCK_BUSY;
    Out* o = p->outputBitstream;
    p->bitstreamBufferPtr = o->data;
    p->bitstreamSizeInBytes = o->size;
    p->outputTimeStamp = o->number;
    return NV_ENC_SUCCESS;
}

static NVENCSTATUS NVENCAPI unlock_output(void* s, NV_ENC_OUTPUT_PTR p) { return (void)s, (void)p, NV_ENC_SUCCESS; }

static NVENCSTATUS NVENCAPI create(NV_ENCODE_API_FUNCTION_LIST* f) {
    f->nvEncOpenEncodeSessionEx = open_session;
    f->nvEncDestroyEncoder = destroy;
    f->nvEncGetEncodeCaps = caps;
    f->nvEncGetEncodeGUIDCount = one;
    f->nvEncGetEncodeGUIDs = codecs;
    f->nvEncGetInputFormatCount = one_of;
    f->nvEncGetInputFormats = formats;
    f->nvEncGetEncodePresetCount = one_of;
    f->nvEncGetEncodePresetGUIDs = presets;
    f->nvEncGetEncodePresetConfigEx = preset;
    f->nvEncInitializeEncoder = initialize;
    f->nvEncRegisterAsyncEvent = register_event;
    f->nvEncUnregisterAsyncEvent = unregister_event;
    f->nvEncCreateBitstreamBuffer = create_output;
    f->nvEncDestroyBitstreamBuffer = destroy_output;
    f->nvEncRegisterResource = register_input;
    f->nvEncUnregisterResource = unregister_input;
    f->nvEncMapInputResource = map;
    f->nvEncUnmapInputResource = unmap;
    f->nvEncEncodePicture = encode;
    f->nvEncLockBitstream = lock_output;
    f->nvEncUnlockBitstream = unlock_output;
    return NV_ENC_SUCCESS;
}

static NVENCSTATUS NVENCAPI most(uint32_t* v) {
    *v = NVENCAPI_MAJOR_VERSION << 4 | NVENCAPI_MINOR_VERSION;
    return NV_ENC_SUCCESS;
}

static void* find(const char* name) {
    return lstrcmpA(name, "NvEncodeAPICreateInstance") ? (void*)most : (void*)create;
}

/* What the test calls. */

/* Puts this driver in the real one's place. A picture takes `ms`, and the end of a stream `end`. */
void fake_driver(uint32_t ms, uint32_t end) {
    enc_nvenc_find = find;
    picture_ms = ms;
    end_ms = end;
}

/* So many of the next calls that give it a picture, or the end, find it busy. */
void fake_busy(int32_t n) { busy_for = n; }
/* Has it begin no picture before the end of the stream, as if each could still be a B-frame's other. */
void fake_keeps(int32_t on) { keeps = (uint32_t)on; }
/* Has it say that it can do so many B-frames in a row. */
void fake_b_frames(uint32_t n) { most_between = n; }
/* So many of the next pictures can't be mapped, and packets not be read. */
void fake_fails(int32_t to_map, int32_t to_lock) {
    fails_to_map = to_map;
    fails_to_lock = to_lock;
}

int32_t fake_sessions(void) { return sessions; }

/* Waits until its GPU has done all it was given. */
void fake_settle(void) {
    AcquireSRWLockExclusive(&lock);
    while (finished != given) {
        ReleaseSRWLockExclusive(&lock);
        Sleep(1);
        AcquireSRWLockExclusive(&lock);
    }
    ReleaseSRWLockExclusive(&lock);
}

size_t fake_said(uint8_t* out, size_t room) {
    AcquireSRWLockExclusive(&lock);
    size_t n = used < room ? used : room;
    CopyMemory(out, text, n);
    used = 0;
    ReleaseSRWLockExclusive(&lock);
    return n;
}
