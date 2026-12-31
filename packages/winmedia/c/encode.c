/* What NVENC, AMF, oneVPL and Media Foundation have in common: the textures frames are copied into, the
 * queue in front of the library, and taking a packet at a time. encoding.calx wraps it. */
#include "encode.h"

static const EncApi* const apis[] = {&enc_nvenc, &enc_amf, &enc_mf, &enc_vpl};

uint64_t enc_level_bits(uint32_t level) {
    /* Table A-1 of H.264, in units of 1,200 bits, and High has 1,250. */
    static const struct {
        uint32_t level, most;
    } table[] = {{62, 800000}, {61, 480000}, {60, 240000}, {52, 240000}, {51, 240000}, {50, 135000}, {42, 50000},
                 {41, 50000},  {40, 20000},  {32, 20000},  {31, 14000},  {30, 10000}};
    for (size_t i = 0; i < sizeof table / sizeof *table; i++)
        if (level >= table[i].level) return (uint64_t)table[i].most * 1250;
    return 4000 * 1250;
}

void enc_nap(void) {
    /* Sleep(1) can be 16 ms. A timer of this kind isn't, and is there from Windows 10 1803. */
    HANDLE t = CreateWaitableTimerExW(NULL, NULL, CREATE_WAITABLE_TIMER_HIGH_RESOLUTION, TIMER_ALL_ACCESS);
    LARGE_INTEGER due = {.QuadPart = -10000};
    if (t && SetWaitableTimer(t, &due, 0, NULL, NULL, FALSE)) WaitForSingleObject(t, 20);
    else Sleep(1);
    if (t) CloseHandle(t);
}

/* The library's own names never have a folder, and one given for a test may not either. */
static HRESULT load(Enc* e, const uint8_t* name, size_t n, uint64_t* version) {
    wchar_t* other = NULL;
    if (n) {
        for (size_t i = 0; i < n; i++)
            if (name[i] == '/' || name[i] == '\\' || name[i] == ':') return E_INVALIDARG;
        other = wm_wide(name, n);
        if (!other) return E_INVALIDARG;
    }
    e->dll = wm_system_dll(other ? other : e->api->library);
    wm_free(other);
    return e->dll ? e->api->load(e, version) : ENC_NO_LIBRARY;
}

static void close(Enc* e) {
    if (e->open) e->api->close(e);
    e->open = 0;
    for (int i = 0; i < ENC_MOST_SLOTS; i++) {
        if (e->in[i]) wm11_texture_drop(e->in[i]);
        e->in[i] = NULL;
        e->used[i] = 0;
    }
    e->held_from = e->held_count = e->inside = 0;
    e->ending = e->ended = e->out_there = e->out_ready = 0;
    e->lost = S_OK;
}

/* Gives back everything. The library is unloaded last, as the others are its. */
int32_t wm_enc_drop(Enc* e) {
    close(e);
    if (e->dll) FreeLibrary(e->dll);
    wm11_device_drop(e->dev);
    wm_free(e);
    return S_OK;
}

/* An encoder of one of the makers' on a device, not open yet. `name` is another library to look in,
 * or nothing. `can` is null when what it can do is known. */
int32_t wm_enc_new(uint32_t maker, Dev11* dev, const uint8_t* name, size_t n, EncCan* can, Enc** out) {
    *out = NULL;
    if (can) memset(can, 0, sizeof *can);
    if (maker >= sizeof apis / sizeof *apis) return E_INVALIDARG;
    Enc* e = wm_alloc(sizeof *e);
    if (!e) return E_OUTOFMEMORY;
    e->api = apis[maker];
    e->dev = wm11_retain(dev);
    uint64_t version = 0;
    HRESULT hr = load(e, name, n, &version);
    if (can) can->version = version;
    if (SUCCEEDED(hr)) {
        hr = wm11_device_status(dev);
        if (SUCCEEDED(hr) && can) hr = e->api->can(e, can);
        /* The library has other names for a device that went meanwhile. */
        if (FAILED(hr) && FAILED(wm11_device_status(dev))) hr = DXGI_ERROR_DEVICE_REMOVED;
    }
    if (FAILED(hr)) {
        wm_enc_drop(e);
        return hr;
    }
    *out = e;
    return S_OK;
}

int32_t wm_enc_open(Enc* e, const EncAsk* ask) {
    close(e);
    HRESULT hr = wm11_device_status(e->dev);
    if (FAILED(hr)) return hr;
    if (ask->slots < 2 || ask->slots > ENC_MOST_SLOTS || !ask->rate_num || !ask->rate_den) return E_INVALIDARG;
    e->ask = *ask;
    uint32_t format = ask->format == ENC_NV12 ? DXGI_FORMAT_NV12 : DXGI_FORMAT_B8G8R8A8_UNORM;
    /* The textures have to be marked as an encoder's where the GPU can. NVIDIA's driver doesn't keep
     * drawing, copies and encoding in order for an NV12 texture that isn't: with two or more frames
     * inside, the encoder saw later pictures than the ones it was given. */
    UINT can = 0;
    hr = ID3D11Device_CheckFormatSupport(e->dev->dev, (DXGI_FORMAT)format, &can);
    uint32_t mark = (can & D3D11_FORMAT_SUPPORT_VIDEO_ENCODER) != 0;
    for (uint32_t i = 0; !e->api->copy && SUCCEEDED(hr) && i < ask->slots; i++)
        hr = wm11_texture_new(e->dev, ask->width, ask->height, format, WM11_GPU, mark, &e->in[i]);
    if (SUCCEEDED(hr)) {
        e->open = 1;
        hr = e->api->open(e);
    }
    if (FAILED(hr)) {
        if (FAILED(wm11_device_status(e->dev))) hr = DXGI_ERROR_DEVICE_REMOVED;
        close(e);
    }
    return hr;
}

/* A failure means the encoder is gone when the device is, whatever the library calls it. */
static HRESULT gone(Enc* e, HRESULT hr) {
    if (FAILED(hr) && hr != ENC_FULL && FAILED(wm11_device_status(e->dev))) hr = DXGI_ERROR_DEVICE_REMOVED;
    if (hr == DXGI_ERROR_DEVICE_REMOVED) e->lost = hr;
    return hr;
}

/* Hands the library what it has room for. */
static HRESULT pump(Enc* e) {
    while (e->held_count) {
        uint32_t at = e->held[e->held_from];
        HRESULT hr = e->api->put(e, at, e->key[at]);
        if (hr == ENC_FULL) return S_OK;
        if (FAILED(hr)) return hr;
        e->held_from = (e->held_from + 1) % ENC_MOST_SLOTS;
        e->held_count--;
    }
    if (e->ending && !e->ended) {
        HRESULT hr = e->api->end(e);
        if (hr == ENC_FULL) return S_OK;
        if (FAILED(hr)) return hr;
        e->ended = 1;
    }
    return S_OK;
}

/* Copies the texture and queues the copy, so the caller has it back when this returns. */
int32_t wm_enc_submit(Enc* e, Tex11* from, uint64_t number, uint32_t key) {
    if (!e->open) return DXGI_ERROR_INVALID_CALL;
    if (FAILED(e->lost)) return e->lost;
    if (from->dev->dev != e->dev->dev) return ENC_ELSEWHERE;
    if (e->inside >= e->ask.slots) return ENC_FULL;
    if (e->ending) {
        /* All of what came before the end has to be out. */
        if (e->inside) return DXGI_ERROR_INVALID_CALL;
        e->ending = e->ended = 0;
    }
    uint32_t at = 0;
    while (e->used[at]) at++;
    HRESULT hr = e->api->copy ? e->api->copy(e, at, from) : wm11_copy(from, e->in[at]);
    if (hr == DXGI_ERROR_INVALID_CALL && SUCCEEDED(wm11_device_status(e->dev))) return ENC_UNUSABLE;
    if (FAILED(hr)) return gone(e, hr);
    e->copied++;
    e->used[at] = 1;
    e->number[at] = number;
    e->key[at] = key != 0;
    e->held[(e->held_from + e->held_count) % ENC_MOST_SLOTS] = (uint8_t)at;
    e->held_count++;
    e->inside++;
    hr = pump(e);
    if (FAILED(hr)) {
        /* The caller has it back as if it had never been given, so it mustn't be encoded later. It's the
         * last in the queue, whichever of them failed. */
        e->held_count--;
        e->inside--;
        e->used[at] = 0;
    }
    return gone(e, hr);
}

/* The bytes up to the first slice say whether it's an IDR picture, and whether its parameter sets are
 * with it. */
static int look(const uint8_t* p, size_t n, int* has_sets) {
    *has_sets = 0;
    for (size_t i = 0; i + 3 < n; i++) {
        if (p[i] || p[i + 1] || p[i + 2] != 1) continue;
        int kind = p[i + 3] & 31;
        if (kind == 7) *has_sets = 1;
        if (kind == 1 || kind == 5) return kind == 5;
        i += 2;
    }
    return 0;
}

/* The next packet: its size, its frame's number and whether it's a keyframe. S_FALSE when none came
 * within `ms`. It stays until wm_enc_read. */
int32_t wm_enc_next(Enc* e, uint32_t ms, size_t* size, uint64_t* number, uint32_t* key) {
    if (!e->open) return DXGI_ERROR_INVALID_CALL;
    if (FAILED(e->lost)) return e->lost;
    ULONGLONG until = GetTickCount64() + ms;
    while (!e->out_ready) {
        HRESULT hr = pump(e);
        if (FAILED(hr)) return gone(e, hr);
        if (!e->out_there) {
            ULONGLONG now = GetTickCount64();
            hr = e->api->next(e, now < until ? (uint32_t)(until - now) : 0, &e->out);
            if (FAILED(hr)) return gone(e, hr);
            e->out_there = hr == S_OK;
        }
        if (e->out_there) {
            /* A failure from here on leaves the packet where it is, for the next call. */
            int has_sets;
            e->is_key = look(e->out.data, e->out.size, &has_sets);
            e->head_size = 0;
            if (e->is_key && !has_sets) {
                hr = e->api->header ? e->api->header(e, e->head, sizeof e->head, &e->head_size) : E_UNEXPECTED;
                if (FAILED(hr)) return gone(e, hr);
            }
            e->out_ready = 1;
            break;
        }
        int asks_again = !e->api->waits || e->held_count || (e->ending && !e->ended);
        if (!asks_again || GetTickCount64() >= until) {
            /* A GPU that went away often just never answers. */
            hr = wm11_device_status(e->dev);
            return FAILED(hr) ? gone(e, hr) : S_FALSE;
        }
        enc_nap();
    }
    *size = e->head_size + e->out.size;
    *number = e->out.number;
    *key = (uint32_t)e->is_key;
    return S_OK;
}

/* Copies the packet out, and makes its frame's texture free again. `n` is what wm_enc_next said. */
int32_t wm_enc_read(Enc* e, uint8_t* into, size_t n) {
    if (!e->out_ready || n != e->head_size + e->out.size) return DXGI_ERROR_INVALID_CALL;
    memcpy(into, e->head, e->head_size);
    memcpy(into + e->head_size, e->out.data, e->out.size);
    e->out_there = e->out_ready = 0;
    e->api->read(e);
    for (uint32_t i = 0; i < e->ask.slots; i++) {
        if (e->used[i] && e->number[i] == e->out.number) {
            e->used[i] = 0;
            e->inside--;
            return S_OK;
        }
    }
    return E_UNEXPECTED; /* a packet of no frame that's inside */
}

int32_t wm_enc_end(Enc* e) {
    if (!e->open) return DXGI_ERROR_INVALID_CALL;
    if (FAILED(e->lost)) return e->lost;
    if (e->ending) return S_OK;
    e->ending = 1;
    HRESULT hr = pump(e);
    /* The caller goes on as if it had never asked, so the end mustn't be told of later. */
    if (FAILED(hr)) e->ending = 0;
    return gone(e, hr);
}

/* Makes every call say the device is gone, for testing what a program does then. */
void wm_enc_lose(Enc* e) { e->lost = DXGI_ERROR_DEVICE_REMOVED; }

/* Textures copied on the GPU, one for each frame. */
uint64_t wm_enc_copied(Enc* e) { return e->copied; }
