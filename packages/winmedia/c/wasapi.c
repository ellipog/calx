/* Sound from WASAPI in shared mode, woken by its event: what the computer plays, what one program
 * plays, or a microphone. wasapi.calx wraps it.
 *
 * Each packet is copied out whole and given back at once, with what WASAPI said of it. Everything
 * else, silence and gaps included, is the media package's. A device that goes is told as such and
 * not as an error, and so is another one that becomes the default. No name or ID of a device leaves
 * this file. */
#include "wasapi.h"
#include <avrt.h>
#include <ksmedia.h>
#include "narrow.h"

enum { SOUND_SYSTEM, SOUND_PROGRAM, SOUND_ALL_BUT, SOUND_MICROPHONE };
/* The kinds of sample, as wasapi.calx names them. */
enum { SAMPLE_NONE, SAMPLE_I16, SAMPLE_I24, SAMPLE_I32, SAMPLE_F32 };
/* What wm_sound_next came to. */
enum { NEXT_NOTHING, NEXT_PACKET, NEXT_CHANGED, NEXT_LOST, NEXT_LARGER };

/* How much sound WASAPI keeps for a thread that's late, in 100 ns. */
#define BUFFER_TIME 2000000
/* What's said to be longer than this isn't a packet. They have 10 ms or so. */
#define MOST_SECONDS 10
/* The highest rate the media package takes. */
#define HIGHEST_RATE 384000

static const GUID pcm = {STATIC_KSDATAFORMAT_SUBTYPE_PCM};
static const GUID ieee_float = {STATIC_KSDATAFORMAT_SUBTYPE_IEEE_FLOAT};
/* The Windows SDK's headers, which a static library is built with, declare these for C and define
 * them nowhere, not even with <initguid.h>. */
static const GUID N_CLSID_Devices = {0xbcde0395, 0xe52f, 0x467c, {0x8e, 0x3d, 0xc4, 0x57, 0x92, 0x91, 0x69, 0x2e}};
static const GUID NIID_Devices = {0xa95664d2, 0x9614, 0x4f35, {0xa7, 0x46, 0xde, 0x8d, 0xb6, 0x36, 0x17, 0xe6}};
static const GUID NIID_Watch = {0x7991eec9, 0x7e89, 0x4d85, {0x83, 0x90, 0x6c, 0x70, 0x3c, 0xec, 0x60, 0xc0}};
static const GUID NIID_Client = {0x1cb9ad4c, 0xdbfa, 0x4c32, {0xb1, 0x78, 0xc2, 0xf5, 0x68, 0xa7, 0x03, 0xb2}};
static const GUID NIID_Capture = {0xc8adbd64, 0xe71e, 0x48a0, {0xa4, 0xde, 0x18, 0x5c, 0x39, 0x5c, 0xd3, 0x17}};
static const GUID NIID_Ready = {0x41d949ab, 0x9862, 0x444a, {0x80, 0xf6, 0xc2, 0x61, 0x33, 0x4d, 0xa5, 0xeb}};

/* Told by the system when the default device changes, on a thread of its own, where it only sets an
 * event. The system may still be in a call when it's let go, so it lasts until the last reference. */
typedef struct Watch {
    IMMNotificationClient client;
    volatile LONG refs;
    EDataFlow flow;
    HANDLE changed;
} Watch;

/* Told that a program's sound is ready. It holds what the system was given until that's done, which
 * may be after nobody waits for it any more. */
typedef struct Ready {
    IActivateAudioInterfaceCompletionHandler handler;
    volatile LONG refs;
    HANDLE done;
    NLoopbackParams params;
    PROPVARIANT blob;
} Ready;

typedef struct Sound {
    const SoundSystem* system;
    int32_t from;
    uint32_t process;
    uint32_t channels;
    CO_MTA_USAGE_COOKIE com;
    IMMDeviceEnumerator* devices;
    Watch* watch;
    int watching;
    HANDLE ready;
    /* What's open. */
    IAudioClient* client;
    IAudioCaptureClient* capture;
    LPWSTR id;
    uint32_t rate, given, sample, frame_bytes, room;
    int started;
    /* The system converts, so its count of frames isn't in the frames it gives. */
    int converted;
    uint64_t counted;
    int any;
    /* The default device changed. What this one still has comes first, up to so many packets. */
    int leaving;
} Sound;

#define TAKEN(p) ((void)((p) && (wm_count(WM_REFS, 1), 0)))
#define LET_GO(p)                 \
    do {                          \
        if (p) {                  \
            wm_count(WM_REFS, -1); \
            WM_RELEASE(p);        \
        }                         \
    } while (0)

static HRESULT new_event(HANDLE* out) {
    *out = CreateEventW(NULL, FALSE, FALSE, NULL);
    if (!*out) return wm_last();
    wm_count(WM_HANDLES, 1);
    return S_OK;
}

static void close_event(HANDLE* h) {
    if (!*h) return;
    CloseHandle(*h);
    wm_count(WM_HANDLES, -1);
    *h = NULL;
}

/* The watch. */

static HRESULT STDMETHODCALLTYPE watch_query(IMMNotificationClient* p, REFIID iid, void** out) {
    if (!out) return E_POINTER;
    *out = NULL;
    if (!IsEqualGUID(iid, &IID_IUnknown) && !IsEqualGUID(iid, &NIID_Watch) &&
        !IsEqualGUID(iid, &IID_IAgileObject))
        return E_NOINTERFACE;
    *out = p;
    IMMNotificationClient_AddRef(p);
    return S_OK;
}

static ULONG STDMETHODCALLTYPE watch_add(IMMNotificationClient* p) { return InterlockedIncrement(&((Watch*)p)->refs); }

static ULONG STDMETHODCALLTYPE watch_release(IMMNotificationClient* p) {
    Watch* w = (Watch*)p;
    ULONG left = InterlockedDecrement(&w->refs);
    if (!left) {
        close_event(&w->changed);
        wm_free(w);
    }
    return left;
}

static HRESULT STDMETHODCALLTYPE watch_state(IMMNotificationClient* p, LPCWSTR id, DWORD state) { return S_OK; }
static HRESULT STDMETHODCALLTYPE watch_added(IMMNotificationClient* p, LPCWSTR id) { return S_OK; }
static HRESULT STDMETHODCALLTYPE watch_removed(IMMNotificationClient* p, LPCWSTR id) { return S_OK; }
static HRESULT STDMETHODCALLTYPE watch_property(IMMNotificationClient* p, LPCWSTR id, const PROPERTYKEY key) {
    return S_OK;
}

static HRESULT STDMETHODCALLTYPE watch_default(IMMNotificationClient* p, EDataFlow flow, ERole role, LPCWSTR id) {
    Watch* w = (Watch*)p;
    if (flow == w->flow && role == eConsole) SetEvent(w->changed);
    return S_OK;
}

static IMMNotificationClientVtbl watch_calls = {watch_query, watch_add,     watch_release, watch_state,
                                                watch_added, watch_removed, watch_default, watch_property};

/* One program's sound. */

static HRESULT STDMETHODCALLTYPE ready_query(IActivateAudioInterfaceCompletionHandler* p, REFIID iid, void** out) {
    if (!out) return E_POINTER;
    *out = NULL;
    /* IAgileObject says that any thread may call it, without which the system refuses it. */
    if (!IsEqualGUID(iid, &IID_IUnknown) && !IsEqualGUID(iid, &NIID_Ready) &&
        !IsEqualGUID(iid, &IID_IAgileObject))
        return E_NOINTERFACE;
    *out = p;
    IActivateAudioInterfaceCompletionHandler_AddRef(p);
    return S_OK;
}

static ULONG STDMETHODCALLTYPE ready_add(IActivateAudioInterfaceCompletionHandler* p) {
    return InterlockedIncrement(&((Ready*)p)->refs);
}

static ULONG STDMETHODCALLTYPE ready_release(IActivateAudioInterfaceCompletionHandler* p) {
    Ready* r = (Ready*)p;
    ULONG left = InterlockedDecrement(&r->refs);
    if (!left) {
        close_event(&r->done);
        wm_free(r);
    }
    return left;
}

static HRESULT STDMETHODCALLTYPE ready_done(IActivateAudioInterfaceCompletionHandler* p,
                                            IActivateAudioInterfaceAsyncOperation* operation) {
    SetEvent(((Ready*)p)->done);
    return S_OK;
}

static IActivateAudioInterfaceCompletionHandlerVtbl ready_calls = {ready_query, ready_add, ready_release, ready_done};

static HRESULT activate_program(Sound* s) {
    Ready* r = wm_alloc(sizeof *r);
    if (!r) return E_OUTOFMEMORY;
    r->handler.lpVtbl = &ready_calls;
    r->refs = 1;
    HRESULT hr = new_event(&r->done);
    if (FAILED(hr)) {
        wm_free(r);
        return hr;
    }
    r->params.activation = 1;
    r->params.process = s->process;
    r->params.mode = s->from == SOUND_ALL_BUT;
    r->blob.vt = VT_BLOB;
    r->blob.blob.cbSize = sizeof r->params;
    r->blob.blob.pBlobData = (BYTE*)&r->params;
    IActivateAudioInterfaceAsyncOperation* operation = NULL;
    hr = s->system->activate(N_PROCESS_LOOPBACK, &NIID_Client, &r->blob, &r->handler, &operation);
    if (SUCCEEDED(hr)) {
        TAKEN(operation);
        DWORD got = WaitForSingleObject(r->done, s->system->patience);
        if (got == WAIT_TIMEOUT) {
            hr = HRESULT_FROM_WIN32(WAIT_TIMEOUT);
        } else if (got != WAIT_OBJECT_0) {
            hr = wm_last();
        } else {
            HRESULT how = E_FAIL;
            IUnknown* made = NULL;
            hr = IActivateAudioInterfaceAsyncOperation_GetActivateResult(operation, &how, &made);
            if (SUCCEEDED(hr)) hr = how;
            if (SUCCEEDED(hr) && !made) hr = E_FAIL;
            if (SUCCEEDED(hr)) hr = IUnknown_QueryInterface(made, &NIID_Client, (void**)&s->client);
            if (SUCCEEDED(hr)) TAKEN(s->client);
            WM_RELEASE(made);
        }
    }
    LET_GO(operation);
    IActivateAudioInterfaceCompletionHandler_Release(&r->handler);
    return hr;
}

static HRESULT activate_device(Sound* s) {
    IMMDevice* device = NULL;
    HRESULT hr = IMMDeviceEnumerator_GetDefaultAudioEndpoint(
        s->devices, s->from == SOUND_MICROPHONE ? eCapture : eRender, eConsole, &device);
    if (FAILED(hr)) return hr;
    TAKEN(device);
    hr = IMMDevice_GetId(device, &s->id);
    if (SUCCEEDED(hr)) hr = IMMDevice_Activate(device, &NIID_Client, CLSCTX_ALL, NULL, (void**)&s->client);
    if (SUCCEEDED(hr)) TAKEN(s->client);
    LET_GO(device);
    return hr;
}

/* Whether the default device is still the one that's open. A change is told of once more after the
 * device that went was replaced by the one that's open. */
static int same_device(Sound* s) {
    IMMDevice* device = NULL;
    LPWSTR id = NULL;
    if (!s->id) return 0;
    if (FAILED(IMMDeviceEnumerator_GetDefaultAudioEndpoint(
            s->devices, s->from == SOUND_MICROPHONE ? eCapture : eRender, eConsole, &device)))
        return 0;
    int same = SUCCEEDED(IMMDevice_GetId(device, &id)) && lstrcmpW(id, s->id) == 0;
    CoTaskMemFree(id);
    IMMDevice_Release(device);
    return same;
}

/* Formats. */

/* The kind of sample of a format that's what the media package reads, or SAMPLE_NONE. */
static uint32_t sample_of(const WAVEFORMATEX* f) {
    int whole = f->wFormatTag == WAVE_FORMAT_PCM;
    int real = f->wFormatTag == WAVE_FORMAT_IEEE_FLOAT;
    if (f->wFormatTag == WAVE_FORMAT_EXTENSIBLE) {
        if (f->cbSize < sizeof(WAVEFORMATEXTENSIBLE) - sizeof(WAVEFORMATEX)) return SAMPLE_NONE;
        const WAVEFORMATEXTENSIBLE* e = (const WAVEFORMATEXTENSIBLE*)f;
        whole = IsEqualGUID(&e->SubFormat, &pcm);
        real = IsEqualGUID(&e->SubFormat, &ieee_float);
    }
    if (!f->nChannels || !f->nSamplesPerSec || f->nBlockAlign != f->nChannels * (f->wBitsPerSample / 8)) return SAMPLE_NONE;
    if (real) return f->wBitsPerSample == 32 ? SAMPLE_F32 : SAMPLE_NONE;
    if (!whole) return SAMPLE_NONE;
    /* 24 bits in 32 are the upper ones, so they're 32 with the last ones 0. */
    return f->wBitsPerSample == 16   ? SAMPLE_I16
           : f->wBitsPerSample == 24 ? SAMPLE_I24
           : f->wBitsPerSample == 32 ? SAMPLE_I32
                                     : SAMPLE_NONE;
}

/* Opens the stream in the device's own format where that has the channels the program wants, or one.
 * Otherwise, and for a program's sound, which has no format of its own, the system converts. */
static HRESULT open_stream(Sound* s) {
    /* Where the usual speakers for so many channels are: front, middle, bass, back, side. */
    static const DWORD places[] = {0, 0x4, 0x3, 0x7, 0x33, 0x37, 0x3f, 0x13f, 0x63f};
    DWORD flags = AUDCLNT_STREAMFLAGS_EVENTCALLBACK;
    if (s->from != SOUND_MICROPHONE) flags |= AUDCLNT_STREAMFLAGS_LOOPBACK;
    WAVEFORMATEXTENSIBLE ours = {0};
    WAVEFORMATEX* own = &ours.Format;
    WAVEFORMATEX* mix = NULL;
    const WAVEFORMATEX* f = own;
    uint32_t rate = 48000;
    HRESULT hr = S_OK;
    if (s->id) {
        hr = IAudioClient_GetMixFormat(s->client, &mix);
        if (FAILED(hr)) return hr;
        int known = mix->nSamplesPerSec && mix->nSamplesPerSec <= HIGHEST_RATE;
        if (known) rate = mix->nSamplesPerSec;
        if (known && sample_of(mix) != SAMPLE_NONE && (mix->nChannels == 1 || mix->nChannels == s->channels)) f = mix;
    }
    s->converted = f == own;
    if (s->converted) {
        own->wFormatTag = WAVE_FORMAT_IEEE_FLOAT;
        own->nChannels = (WORD)s->channels;
        own->nSamplesPerSec = rate;
        own->wBitsPerSample = 32;
        own->nBlockAlign = (WORD)(s->channels * 4);
        own->nAvgBytesPerSec = rate * own->nBlockAlign;
        if (s->channels > 2) {
            /* More than two have to say where they are. */
            own->wFormatTag = WAVE_FORMAT_EXTENSIBLE;
            own->cbSize = sizeof ours - sizeof ours.Format;
            ours.Samples.wValidBitsPerSample = 32;
            ours.dwChannelMask = places[s->channels];
            ours.SubFormat = ieee_float;
        }
        flags |= AUDCLNT_STREAMFLAGS_AUTOCONVERTPCM | AUDCLNT_STREAMFLAGS_SRC_DEFAULT_QUALITY;
    }
    s->rate = f->nSamplesPerSec;
    s->given = f->nChannels;
    s->sample = sample_of(f);
    s->frame_bytes = f->nBlockAlign;
    hr = IAudioClient_Initialize(s->client, AUDCLNT_SHAREMODE_SHARED, flags, BUFFER_TIME, 0, f, NULL);
    CoTaskMemFree(mix);
    if (SUCCEEDED(hr)) hr = IAudioClient_SetEventHandle(s->client, s->ready);
    /* What there's room for to begin with is what was asked for, or a device's whole buffer. A
     * program's sound isn't asked about: Windows gives any number for it, and says it worked. */
    UINT32 whole = 0;
    s->room = (UINT32)(s->rate * (uint64_t)BUFFER_TIME / 10000000);
    if (SUCCEEDED(hr) && s->watch) hr = IAudioClient_GetBufferSize(s->client, &whole);
    if (whole > s->room && whole <= s->rate) s->room = whole;
    if (SUCCEEDED(hr)) hr = IAudioClient_GetService(s->client, &NIID_Capture, (void**)&s->capture);
    if (SUCCEEDED(hr)) TAKEN(s->capture);
    if (SUCCEEDED(hr)) hr = IAudioClient_Start(s->client);
    s->started = SUCCEEDED(hr);
    return hr;
}

void wm_sound_close(void* p) {
    Sound* s = p;
    if (s->started) IAudioClient_Stop(s->client);
    s->started = s->leaving = 0;
    LET_GO(s->capture);
    LET_GO(s->client);
    CoTaskMemFree(s->id);
    s->id = NULL;
}

void wm_sound_drop(void* p) {
    Sound* s = p;
    wm_sound_close(s);
    if (s->watching) IMMDeviceEnumerator_UnregisterEndpointNotificationCallback(s->devices, &s->watch->client);
    if (s->watch) IMMNotificationClient_Release(&s->watch->client);
    LET_GO(s->devices);
    close_event(&s->ready);
    if (s->com) {
        CoDecrementMTAUsage(s->com);
        wm_count(WM_APARTMENTS, -1);
    }
    wm_free(s);
}

static HRESULT STDMETHODCALLTYPE system_devices(IMMDeviceEnumerator** out) {
    return CoCreateInstance(&N_CLSID_Devices, NULL, CLSCTX_ALL, &NIID_Devices, (void**)out);
}

static const SoundSystem windows = {system_devices, ActivateAudioInterfaceAsync, 5000};

/* Gets ready to open a device, and to be told of another. Nothing is opened yet. `system` is null
 * for the real one. */
int32_t wm_sound_new(int32_t from, uint32_t process, uint32_t channels, const void* system, void** out) {
    *out = NULL;
    Sound* s = wm_alloc(sizeof *s);
    if (!s) return E_OUTOFMEMORY;
    s->system = system ? system : &windows;
    s->from = from;
    s->process = process;
    s->channels = channels;
    /* Keeps COM's shared apartment there for as long as this is, whatever threads come and go, and
     * whether or not this one started COM. */
    HRESULT hr = CoIncrementMTAUsage(&s->com);
    if (SUCCEEDED(hr)) {
        wm_count(WM_APARTMENTS, 1);
        hr = new_event(&s->ready);
    }
    if (SUCCEEDED(hr) && (from == SOUND_SYSTEM || from == SOUND_MICROPHONE)) {
        hr = s->system->devices(&s->devices);
        if (SUCCEEDED(hr)) TAKEN(s->devices);
        if (SUCCEEDED(hr)) {
            s->watch = wm_alloc(sizeof *s->watch);
            hr = s->watch ? S_OK : E_OUTOFMEMORY;
        }
        if (SUCCEEDED(hr)) {
            s->watch->client.lpVtbl = &watch_calls;
            s->watch->refs = 1;
            s->watch->flow = from == SOUND_MICROPHONE ? eCapture : eRender;
            hr = new_event(&s->watch->changed);
        }
        if (SUCCEEDED(hr)) hr = IMMDeviceEnumerator_RegisterEndpointNotificationCallback(s->devices, &s->watch->client);
        s->watching = SUCCEEDED(hr);
    }
    if (FAILED(hr)) {
        wm_sound_drop(s);
        return hr;
    }
    *out = s;
    return S_OK;
}

/* Opens the device that's the default now, or the program's sound, and starts it. `facts` gets the
 * rate, the channels, the kind of sample, and how many frames to have room for to begin with. */
int32_t wm_sound_open(void* p, int64_t* facts) {
    Sound* s = p;
    wm_sound_close(s);
    s->any = s->leaving = 0;
    s->counted = 0;
    ResetEvent(s->ready);
    /* Before the default device is asked for: a change from here on is told. */
    if (s->watch) ResetEvent(s->watch->changed);
    HRESULT hr = s->watch ? activate_device(s) : activate_program(s);
    if (SUCCEEDED(hr)) hr = open_stream(s);
    if (FAILED(hr)) {
        wm_sound_close(s);
        return hr;
    }
    facts[0] = s->rate;
    facts[1] = s->given;
    facts[2] = s->sample;
    facts[3] = s->room;
    return S_OK;
}

/* What a device that went says, or the sound service that stopped or started again. */
static int is_lost(HRESULT hr) {
    return hr == AUDCLNT_E_DEVICE_INVALIDATED || hr == AUDCLNT_E_RESOURCES_INVALIDATED ||
           hr == AUDCLNT_E_SERVICE_NOT_RUNNING || hr == HRESULT_FROM_WIN32(RPC_S_SERVER_UNAVAILABLE) ||
           hr == HRESULT_FROM_WIN32(RPC_S_CALL_FAILED);
}

/* Takes the packet that's waiting, if there's one, and gives it back to WASAPI at once. One there
 * isn't room for stays the next one, and `facts` says how long it is. */
static HRESULT take(Sound* s, uint8_t* out, size_t room, int64_t* facts) {
    UINT32 waiting = 0;
    HRESULT hr = IAudioCaptureClient_GetNextPacketSize(s->capture, &waiting);
    if (FAILED(hr) || !waiting) return hr;
    BYTE* data = NULL;
    UINT32 frames = 0;
    DWORD flags = 0;
    UINT64 position = 0, time = 0;
    hr = IAudioCaptureClient_GetBuffer(s->capture, &data, &frames, &flags, &position, &time);
    if (FAILED(hr) || hr == AUDCLNT_S_BUFFER_EMPTY) return hr;
    /* The samples of a silent packet may be anything. */
    size_t bytes = flags & AUDCLNT_BUFFERFLAGS_SILENT ? 0 : (size_t)frames * s->frame_bytes;
    int fits = bytes <= room, sane = bytes <= (size_t)s->rate * s->frame_bytes * MOST_SECONDS;
    if (fits && sane && bytes) CopyMemory(out, data, bytes);
    hr = IAudioCaptureClient_ReleaseBuffer(s->capture, fits || !sane ? frames : 0);
    if (FAILED(hr)) return hr;
    if (!sane) return HRESULT_FROM_WIN32(ERROR_INSUFFICIENT_BUFFER);
    if (!fits) {
        facts[0] = NEXT_LARGER;
        facts[1] = frames;
        return S_OK;
    }
    /* The first packet always says that something is missing before it. */
    if (!s->any) flags &= ~(DWORD)AUDCLNT_BUFFERFLAGS_DATA_DISCONTINUITY;
    s->any = 1;
    if (!time) flags |= AUDCLNT_BUFFERFLAGS_TIMESTAMP_ERROR;
    /* A time that can't be trusted may be any number, also one that's no time at all. */
    if (flags & AUDCLNT_BUFFERFLAGS_TIMESTAMP_ERROR) time = 0;
    facts[0] = NEXT_PACKET;
    facts[1] = frames;
    facts[2] = flags;
    facts[3] = (int64_t)(s->converted ? s->counted : position);
    facts[4] = (int64_t)time;
    s->counted += frames;
    return S_OK;
}

/* Waits for the next packet, at most `ms` milliseconds or for ever for 0xffffffff, and copies it to
 * `out`. `facts` gets what it came to, then a packet's frames, flags, position and time in 100 ns,
 * or the frames of one there's no room for, to be asked for again with more, or what the device
 * that's lost said. It gives nothing at once when `wake` is set, an event or 0.
 * With no device open it waits for one to become the default. */
int32_t wm_sound_next(void* p, uintptr_t wake, uint8_t* out, size_t room, uint32_t ms, int64_t* facts) {
    Sound* s = p;
    ULONGLONG start = GetTickCount64();
    facts[0] = NEXT_NOTHING;
    HANDLE handles[3];
    DWORD n = 0;
    if (wake) handles[n++] = (HANDLE)wake;
    if (s->watch) handles[n++] = s->watch->changed;
    if (s->capture) handles[n++] = s->ready;
    /* Looked at here too, as it isn't waited for while there are packets. */
    if (s->capture && s->watch && !s->leaving && WaitForSingleObject(s->watch->changed, 0) == WAIT_OBJECT_0)
        s->leaving = !same_device(s);
    for (;;) {
        if (s->capture && s->leaving <= 64) {
            HRESULT hr = take(s, out, room, facts);
            if (is_lost(hr)) {
                facts[0] = NEXT_LOST;
                facts[1] = hr;
                return S_OK;
            }
            if (FAILED(hr)) return hr;
            if (facts[0] == NEXT_LARGER) return S_OK;
            if (facts[0] == NEXT_PACKET) {
                if (s->leaving) s->leaving++;
                return S_OK;
            }
        }
        if (s->leaving) {
            facts[0] = NEXT_CHANGED;
            return S_OK;
        }
        ULONGLONG past = GetTickCount64() - start;
        DWORD left = ms == INFINITE ? INFINITE : past >= ms ? 0 : ms - (DWORD)past;
        DWORD got = n ? WaitForMultipleObjects(n, handles, FALSE, left) : (Sleep(left), WAIT_TIMEOUT);
        if (got == WAIT_TIMEOUT) return S_OK;
        if (got >= WAIT_OBJECT_0 + n) return wm_last();
        HANDLE h = handles[got - WAIT_OBJECT_0];
        if (h == (HANDLE)wake) return S_OK;
        if (s->watch && h == s->watch->changed) {
            if (!s->capture) return S_OK;
            s->leaving = !same_device(s);
        }
    }
}

/* Puts this thread among those that the system gives time first for `task`, one of its names such
 * as Audio. */
int32_t wm_boost_start(const uint8_t* task, size_t n, uintptr_t* out) {
    *out = 0;
    wchar_t* name = wm_wide(task, n);
    if (!name) return E_INVALIDARG;
    DWORD index = 0;
    HANDLE h = AvSetMmThreadCharacteristicsW(name, &index);
    HRESULT hr = h ? S_OK : wm_last();
    wm_free(name);
    if (!h) return hr;
    wm_count(WM_HANDLES, 1);
    *out = (uintptr_t)h;
    return S_OK;
}

int32_t wm_boost_end(uintptr_t h) {
    if (!AvRevertMmThreadCharacteristics((HANDLE)h)) return wm_last();
    wm_count(WM_HANDLES, -1);
    return S_OK;
}
