/* Made-up sound devices behind WASAPI's own interfaces, for the package's C to talk to as if they
 * were Windows'. They give the packets a test puts in, write down what they're asked, fail where
 * they're told to, and count what isn't given back. A method nothing should call is null. */
#include "../../c/wasapi.h"
#include <ksmedia.h>
#include <stdarg.h>

/* The Windows SDK declares the audio IIDs but uuid.lib doesn't supply them. Check what the
 * client passes against the interface IDs in audioclient.h, mmdeviceapi.h and objidlbase.h. */
static const GUID client_iid = {0x1cb9ad4c, 0xdbfa, 0x4c32, {0xb1, 0x78, 0xc2, 0xf5, 0x68, 0xa7, 0x03, 0xb2}};
static const GUID capture_iid = {0xc8adbd64, 0xe71e, 0x48a0, {0xa4, 0xde, 0x18, 0x5c, 0x39, 0x5c, 0xd3, 0x17}};
static const GUID watcher_iid = {0x7991eec9, 0x7e89, 0x4d85, {0x83, 0x90, 0x6c, 0x70, 0x3c, 0xec, 0x60, 0xc0}};
static const GUID completion_iid = {0x41d949ab, 0x9862, 0x444a, {0x80, 0xf6, 0xc2, 0x61, 0x33, 0x4d, 0xa5, 0xeb}};
static const GUID agile_iid = {0x94ea2b94, 0xe9cc, 0x49e0, {0xc0, 0xff, 0xee, 0x64, 0xca, 0x8f, 0x5b, 0x90}};

enum { CALL_DEVICES, CALL_REGISTER, CALL_DEFAULT, CALL_ID, CALL_ACTIVATE, CALL_MIX, CALL_INITIALIZE, CALL_EVENT,
       CALL_SIZE, CALL_SERVICE, CALL_START, CALL_NEXT, CALL_GET, CALL_RELEASE, CALL_ASYNC, CALL_RESULT, CALLS };

#define EVERY_TIME 0xffffffff

typedef struct Packet {
    uint32_t frames, flags;
    uint64_t position, time;
    int32_t value;
} Packet;

/* Every object is one of these: its vtable first, as COM has it. */
typedef struct Object {
    const void* calls;
    volatile LONG refs;
    int device;
    IActivateAudioInterfaceCompletionHandler* done;
} Object;

typedef struct Device {
    WAVEFORMATEXTENSIBLE mix;
    Packet packets[256];
    uint32_t first, count;
} Device;

static Device devices[8];
static int now_default;
static volatile LONG alive;
static struct { uint32_t after, code; } fails[CALLS];
static char text[8192];
static size_t used;
static IMMNotificationClient* watcher;
static HANDLE event;
static WAVEFORMATEX given;
static BYTE data[1 << 20];
static int64_t size_says = -1;
static uint32_t held;
static int started, delay = -1;
static struct { INT32 activation; DWORD process; INT32 mode; } asked;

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

/* What call `n` gives, when it's the one that's to fail. */
static HRESULT fate(int n) {
    if (!fails[n].code) return S_OK;
    if (fails[n].after == EVERY_TIME) return (HRESULT)fails[n].code;
    if (fails[n].after) {
        fails[n].after--;
        return S_OK;
    }
    HRESULT hr = (HRESULT)fails[n].code;
    fails[n].code = 0;
    return hr;
}

static void* made(const void* calls, int device) {
    Object* o = HeapAlloc(GetProcessHeap(), HEAP_ZERO_MEMORY, sizeof *o);
    o->calls = calls;
    o->refs = 1;
    o->device = device;
    InterlockedIncrement(&alive);
    return o;
}

static ULONG add(void* p) { return InterlockedIncrement(&((Object*)p)->refs); }

static ULONG release(void* p) {
    Object* o = p;
    ULONG left = InterlockedDecrement(&o->refs);
    if (!left) {
        InterlockedDecrement(&alive);
        if (o->done) IActivateAudioInterfaceCompletionHandler_Release(o->done);
        HeapFree(GetProcessHeap(), 0, o);
    }
    return left;
}

/* Asks an object of the package's for an interface, as the system does. */
static void asks_for(void* object, REFIID iid, const char* otherwise) {
    IUnknown* got = NULL;
    if (FAILED(IUnknown_QueryInterface((IUnknown*)object, iid, (void**)&got))) say(otherwise);
    else IUnknown_Release(got);
}

#define UNKNOWN(T, name)                                                                                   \
    static ULONG STDMETHODCALLTYPE name##_add(T* p) { return add(p); }                                     \
    static ULONG STDMETHODCALLTYPE name##_release(T* p) { return release(p); }                             \
    static HRESULT STDMETHODCALLTYPE name##_query(T* p, REFIID iid, void** out) {                          \
        *out = p;                                                                                          \
        add(p);                                                                                            \
        return S_OK;                                                                                       \
    }

/* Packets. */

UNKNOWN(IAudioCaptureClient, capture)

static Device* its(void* p) { return &devices[((Object*)p)->device]; }

static HRESULT STDMETHODCALLTYPE capture_next(IAudioCaptureClient* p, UINT32* out) {
    HRESULT hr = fate(CALL_NEXT);
    Device* d = its(p);
    *out = d->count ? d->packets[d->first].frames : 0;
    return hr;
}

static HRESULT STDMETHODCALLTYPE capture_get(IAudioCaptureClient* p, BYTE** out, UINT32* frames, DWORD* flags,
                                             UINT64* position, UINT64* time) {
    HRESULT hr = fate(CALL_GET);
    if (hr != S_OK) return hr;
    Device* d = its(p);
    if (held || !started) {
        say("GetBuffer out of order");
        return AUDCLNT_E_OUT_OF_ORDER;
    }
    if (!d->count) return AUDCLNT_S_BUFFER_EMPTY;
    Packet* k = &d->packets[d->first];
    held = k->frames;
    *frames = k->frames;
    *flags = k->flags;
    *position = k->position;
    *time = k->time;
    /* Whoever reads a silent packet's samples falls over. */
    *out = k->flags & AUDCLNT_BUFFERFLAGS_SILENT ? NULL : data;
    uint32_t n = k->frames * given.nChannels;
    for (uint32_t i = 0; i < n && i * 4 < sizeof data - 4; i++) {
        int32_t v = k->value + (int32_t)i;
        if (given.wFormatTag == WAVE_FORMAT_IEEE_FLOAT) ((float*)data)[i] = (float)v / 32768.0f;
        else if (given.wBitsPerSample == 16) ((int16_t*)data)[i] = (int16_t)v;
        else if (given.wBitsPerSample == 24) data[i * 3] = 0, data[i * 3 + 1] = (BYTE)v, data[i * 3 + 2] = (BYTE)(v >> 8);
        else ((int32_t*)data)[i] = v * 65536;
    }
    return S_OK;
}

static HRESULT STDMETHODCALLTYPE capture_back(IAudioCaptureClient* p, UINT32 frames) {
    Device* d = its(p);
    /* Of none, the packet stays, and is the next one again. */
    int stays = held && !frames;
    if (frames != held && !stays) say("ReleaseBuffer of %u and not %u", frames, held);
    held = 0;
    if (stays) return S_OK;
    d->first = (d->first + 1) % 256;
    d->count--;
    /* What was there may be overwritten from now on. */
    FillMemory(data, sizeof data, 0x55);
    return fate(CALL_RELEASE);
}

static IAudioCaptureClientVtbl capture_calls = {capture_query, capture_add,  capture_release,
                                                capture_get,   capture_back, capture_next};

/* The stream. */

UNKNOWN(IAudioClient, client)

static HRESULT STDMETHODCALLTYPE client_mix(IAudioClient* p, WAVEFORMATEX** out) {
    HRESULT hr = fate(CALL_MIX);
    if (FAILED(hr)) return hr;
    WAVEFORMATEXTENSIBLE* m = &its(p)->mix;
    *out = CoTaskMemAlloc(sizeof *m);
    CopyMemory(*out, m, sizeof *m);
    return S_OK;
}

static HRESULT STDMETHODCALLTYPE client_initialize(IAudioClient* p, AUDCLNT_SHAREMODE mode, DWORD flags,
                                                   REFERENCE_TIME buffer, REFERENCE_TIME period, const WAVEFORMATEX* f,
                                                   LPCGUID session) {
    say("Initialize %s 0x%x %u ms, %u Hz %u ch %u bit tag 0x%x", mode == AUDCLNT_SHAREMODE_SHARED ? "shared" : "exclusive",
        flags, (uint32_t)(buffer / 10000), f->nSamplesPerSec, f->nChannels, f->wBitsPerSample, f->wFormatTag);
    if (period || session) say("a period or a session");
    given = *f;
    if (f->wFormatTag == WAVE_FORMAT_EXTENSIBLE) {
        given.wFormatTag = (WORD)((const WAVEFORMATEXTENSIBLE*)f)->SubFormat.Data1;
    }
    return fate(CALL_INITIALIZE);
}

static HRESULT STDMETHODCALLTYPE client_size(IAudioClient* p, UINT32* out) {
    *out = size_says < 0 ? given.nSamplesPerSec / 5 : (UINT32)size_says;
    return fate(CALL_SIZE);
}

static HRESULT STDMETHODCALLTYPE client_event(IAudioClient* p, HANDLE h) {
    event = h;
    return fate(CALL_EVENT);
}

static HRESULT STDMETHODCALLTYPE client_service(IAudioClient* p, REFIID iid, void** out) {
    if (!IsEqualGUID(iid, &capture_iid)) return E_NOINTERFACE;
    HRESULT hr = fate(CALL_SERVICE);
    if (FAILED(hr)) return hr;
    *out = made(&capture_calls, ((Object*)p)->device);
    return S_OK;
}

static HRESULT STDMETHODCALLTYPE client_start(IAudioClient* p) {
    HRESULT hr = fate(CALL_START);
    if (FAILED(hr)) return hr;
    if (!event) say("started without an event");
    started = 1;
    held = 0;
    say("Start");
    if (its(p)->count) SetEvent(event);
    return S_OK;
}

static HRESULT STDMETHODCALLTYPE client_stop(IAudioClient* p) {
    if (held) say("stopped with a packet held");
    started = 0;
    say("Stop");
    return S_OK;
}

static IAudioClientVtbl client_calls = {
    .QueryInterface = client_query,
    .AddRef = client_add,
    .Release = client_release,
    .Initialize = client_initialize,
    .GetBufferSize = client_size,
    .GetMixFormat = client_mix,
    .Start = client_start,
    .Stop = client_stop,
    .SetEventHandle = client_event,
    .GetService = client_service,
};

/* Devices. */

UNKNOWN(IMMDevice, device)

static HRESULT STDMETHODCALLTYPE device_activate(IMMDevice* p, REFIID iid, DWORD context, PROPVARIANT* params, void** out) {
    if (!IsEqualGUID(iid, &client_iid)) return E_NOINTERFACE;
    HRESULT hr = fate(CALL_ACTIVATE);
    if (FAILED(hr)) return hr;
    *out = made(&client_calls, ((Object*)p)->device);
    return S_OK;
}

static HRESULT STDMETHODCALLTYPE device_id(IMMDevice* p, LPWSTR* out) {
    HRESULT hr = fate(CALL_ID);
    if (FAILED(hr)) return hr;
    *out = CoTaskMemAlloc(32);
    wsprintfW(*out, L"device %d", ((Object*)p)->device);
    return S_OK;
}

static IMMDeviceVtbl device_calls = {
    .QueryInterface = device_query,
    .AddRef = device_add,
    .Release = device_release,
    .Activate = device_activate,
    .GetId = device_id,
};

UNKNOWN(IMMDeviceEnumerator, all)

static HRESULT STDMETHODCALLTYPE all_default(IMMDeviceEnumerator* p, EDataFlow flow, ERole role, IMMDevice** out) {
    say("the default %s, role %d", flow == eCapture ? "microphone" : "output", role);
    HRESULT hr = fate(CALL_DEFAULT);
    if (FAILED(hr)) return hr;
    if (!now_default) return HRESULT_FROM_WIN32(ERROR_NOT_FOUND);
    *out = made(&device_calls, now_default);
    return S_OK;
}

static HRESULT STDMETHODCALLTYPE all_register(IMMDeviceEnumerator* p, IMMNotificationClient* c) {
    HRESULT hr = fate(CALL_REGISTER);
    if (FAILED(hr)) return hr;
    asks_for(c, &watcher_iid, "the watcher isn't one");
    watcher = c;
    IMMNotificationClient_AddRef(c);
    return S_OK;
}

static HRESULT STDMETHODCALLTYPE all_unregister(IMMDeviceEnumerator* p, IMMNotificationClient* c) {
    if (c != watcher) say("unregistered another");
    watcher = NULL;
    IMMNotificationClient_Release(c);
    return S_OK;
}

static IMMDeviceEnumeratorVtbl all_calls = {
    .QueryInterface = all_query,
    .AddRef = all_add,
    .Release = all_release,
    .GetDefaultAudioEndpoint = all_default,
    .RegisterEndpointNotificationCallback = all_register,
    .UnregisterEndpointNotificationCallback = all_unregister,
};

static HRESULT STDMETHODCALLTYPE get_devices(IMMDeviceEnumerator** out) {
    HRESULT hr = fate(CALL_DEVICES);
    if (FAILED(hr)) return hr;
    *out = made(&all_calls, 0);
    return S_OK;
}

/* One program's sound. */

UNKNOWN(IActivateAudioInterfaceAsyncOperation, operation)

static HRESULT STDMETHODCALLTYPE operation_result(IActivateAudioInterfaceAsyncOperation* p, HRESULT* how, IUnknown** out) {
    *how = fate(CALL_RESULT);
    *out = SUCCEEDED(*how) ? made(&client_calls, 7) : NULL;
    return S_OK;
}

static IActivateAudioInterfaceAsyncOperationVtbl operation_calls = {operation_query, operation_add, operation_release,
                                                                    operation_result};

static DWORD WINAPI complete(void* p) {
    Object* o = p;
    if (delay > 0) Sleep((DWORD)delay);
    /* The handler may be held by nobody but the operation now. */
    asks_for(o->done, &agile_iid, "the handler isn't agile");
    asks_for(o->done, &completion_iid, "the handler isn't one");
    IActivateAudioInterfaceCompletionHandler_ActivateCompleted(o->done, (IActivateAudioInterfaceAsyncOperation*)o);
    release(o);
    return 0;
}

static HRESULT STDMETHODCALLTYPE get_program(LPCWSTR path, REFIID iid, PROPVARIANT* params,
                                             IActivateAudioInterfaceCompletionHandler* done,
                                             IActivateAudioInterfaceAsyncOperation** out) {
    if (!IsEqualGUID(iid, &client_iid)) return E_NOINTERFACE;
    HRESULT hr = fate(CALL_ASYNC);
    if (FAILED(hr)) return hr;
    if (params->vt != VT_BLOB || params->blob.cbSize != sizeof asked) say("the wrong parameters");
    CopyMemory(&asked, params->blob.pBlobData, sizeof asked);
    char name[64] = {0};
    WideCharToMultiByte(CP_UTF8, 0, path, -1, name, 63, NULL, NULL);
    say("ActivateAudioInterfaceAsync %s kind %d process %u mode %d", name, asked.activation, asked.process, asked.mode);
    Object* o = made(&operation_calls, 7);
    o->done = done;
    IActivateAudioInterfaceCompletionHandler_AddRef(done);
    *out = (IActivateAudioInterfaceAsyncOperation*)o;
    add(o);
    if (delay >= 0) CloseHandle(CreateThread(NULL, 0, complete, o, 0, NULL));
    else complete(o);
    return S_OK;
}

static const SoundSystem fake = {get_devices, get_program, 200};

/* What the test calls. */

const void* fake_system(void) { return &fake; }

/* Makes device `n`, from 1 to 7, with a mix format. `sub` is the sample's tag in a WAVEFORMATEXTENSIBLE, or 0
 * for a plain WAVEFORMATEX. */
void fake_device(int32_t n, uint32_t tag, uint32_t sub, uint32_t rate, uint32_t channels, uint32_t bits) {
    WAVEFORMATEXTENSIBLE* m = &devices[n].mix;
    const GUID g = {STATIC_KSDATAFORMAT_SUBTYPE_PCM};
    ZeroMemory(m, sizeof *m);
    m->Format.wFormatTag = (WORD)(sub ? WAVE_FORMAT_EXTENSIBLE : tag);
    m->Format.nChannels = (WORD)channels;
    m->Format.nSamplesPerSec = rate;
    m->Format.wBitsPerSample = (WORD)bits;
    m->Format.nBlockAlign = (WORD)(channels * (bits / 8));
    m->Format.nAvgBytesPerSec = rate * m->Format.nBlockAlign;
    if (sub) {
        m->Format.cbSize = 22;
        m->Samples.wValidBitsPerSample = (WORD)bits;
        m->SubFormat = g;
        m->SubFormat.Data1 = sub;
    }
}

/* Makes device `n` the default, or none for 0, and tells whoever watches, as the system does: once
 * for each role, and for another kind of device too. */
void fake_default(int32_t n, int32_t tell) {
    now_default = n;
    if (!tell || !watcher) return;
    IMMNotificationClient_OnDefaultDeviceChanged(watcher, eCapture, eConsole, L"a microphone");
    IMMNotificationClient_OnDefaultDeviceChanged(watcher, eRender, eMultimedia, L"an output");
    IMMNotificationClient_OnDeviceStateChanged(watcher, L"an output", 1);
    if (tell > 1) IMMNotificationClient_OnDefaultDeviceChanged(watcher, eRender, eConsole, L"an output");
}

void fake_packet(int32_t n, uint32_t frames, uint32_t flags, uint64_t position, uint64_t time, int32_t value) {
    Device* d = &devices[n];
    Packet k = {frames, flags, position, time, value};
    d->packets[(d->first + d->count++) % 256] = k;
    if (started) SetEvent(event);
}

void fake_wake(void) { SetEvent(event); }

/* How many frames every stream says its buffer has. Windows gives any number for a program's. */
void fake_size(uint32_t frames) { size_says = frames; }

/* Has call `n` fail with `code` once, after it has worked `after` more times, or every time for
 * EVERY_TIME. */
void fake_fail(int32_t n, uint32_t after, uint32_t code) {
    fails[n].after = after;
    fails[n].code = code;
}

/* As it all was at the start, for the next test. */
void fake_reset(void) {
    ZeroMemory(devices, sizeof devices);
    ZeroMemory(fails, sizeof fails);
    now_default = 0;
    used = 0;
    size_says = delay = -1;
}

/* How long a program's sound takes to be ready, in ms, on another thread. -1: at once, inside the call. */
void fake_delay(int32_t ms) { delay = ms; }

/* The objects that haven't been given back, the watcher that's still registered included. */
int32_t fake_alive(void) { return alive + (watcher != NULL) + (started != 0); }

size_t fake_said(uint8_t* out, size_t room) {
    size_t n = used < room ? used : room;
    CopyMemory(out, text, n);
    used = 0;
    return n;
}
