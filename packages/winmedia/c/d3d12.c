/* Direct3D 12: a device, its queues, lists of commands, textures with the state each is in, and
 * fences. d3d12.calx wraps it.
 *
 * Direct3D 12 checks next to nothing without its debug layer, which few machines have, and what's
 * wrong shows as a lost device or as pixels that are wrong on some GPUs. So the rules are kept here,
 * and a call that breaks one is refused with DXGI_ERROR_INVALID_CALL before Direct3D sees it:
 * - A texture is in one state. A list notes the state it needs each in first and leaves it in last,
 *   and what's between the lists is put in when one is submitted, since only then is it known what
 *   came before.
 * - A list isn't begun again, nor its memory touched by the CPU, until the GPU is done with it.
 * - Two queues don't use one texture at a time unless the second was told to come after the first. */
#include "win.h"
#include <d3d12.h>
#include <dxgi1_6.h>

/* The three calls that give a struct. In C they take where to put it, which mingw's macros for them
 * and Visual Studio's don't agree on, so they're called through the table. */
static LUID luid_of(ID3D12Device* d) {
    LUID l;
    d->lpVtbl->GetAdapterLuid(d, &l);
    return l;
}

static D3D12_RESOURCE_DESC desc_of(ID3D12Resource* r) {
    D3D12_RESOURCE_DESC desc;
    r->lpVtbl->GetDesc(r, &desc);
    return desc;
}

static D3D12_CPU_DESCRIPTOR_HANDLE view_of(ID3D12DescriptorHeap* h) {
    D3D12_CPU_DESCRIPTOR_HANDLE at;
    h->lpVtbl->GetCPUDescriptorHandleForHeapStart(h, &at);
    return at;
}

typedef struct Res12 Res12;
typedef struct Queue12 Queue12;

enum { WM12_UP, WM12_DOWN, WM12_ACROSS, WM12_CLEARED, WM12_BARRIERS, WM12_KINDS };

typedef struct Dev12 {
    volatile LONG owners; /* the values Calx holds, and one for each thing made on it */
    ID3D12Device* dev;
    /* Over the states, and over a list being given to a queue. The device's own, which every Dev12 of
     * one shares, as they share its textures and queues. */
    SRWLOCK* lock;
    volatile LONG64 did[WM12_KINDS];
} Dev12;

/* What a queue was told to come after. */
typedef struct After {
    uint64_t queue, value;
} After;

struct Queue12 {
    volatile LONG owners;
    Dev12* dev;
    ID3D12CommandQueue* q;
    ID3D12Fence* fence; /* at `value` once everything submitted so far is done */
    uint64_t id, value;
    D3D12_COMMAND_LIST_TYPE kind;
    After after[16];
};

enum { TEXTURE12, UPLOAD12, READBACK12 };

struct Res12 {
    volatile LONG owners;
    Dev12* dev;
    ID3D12Resource* r;
    ID3D12DescriptorHeap* views; /* the target's, for one that can be cleared */
    int kind, shared;
    uint32_t width, height, planes;
    DXGI_FORMAT format;
    /* For a buffer: how the texture it's for lies in it. */
    D3D12_PLACED_SUBRESOURCE_FOOTPRINT at[2];
    UINT rows[2];
    UINT64 row_bytes[2], bytes;
    /* As the last list that was submitted leaves it. */
    D3D12_RESOURCE_STATES state;
    int filled;
    int in_hand; /* how many threads copy its bytes now, during which no list can have it */
    Queue12* queue; /* which used it last, and that queue's value once it's done */
    uint64_t value;
};

typedef struct Use12 {
    Res12* r;
    D3D12_RESOURCE_STATES first, now;
    int filled;
    Queue12* old; /* the queue that used it before, let go of when this list is */
} Use12;

enum { IDLE12, OPEN12, CLOSED12, GONE12 };

typedef struct List12 {
    Dev12* dev;
    D3D12_COMMAND_LIST_TYPE kind;
    ID3D12CommandAllocator *memory, *memory_before;
    ID3D12GraphicsCommandList *list, *before; /* `before` brings the textures to what `list` needs */
    int phase; /* idle, recording, finished, or given to a queue */
    Use12* uses;
    size_t n, room;
    int64_t did[WM12_KINDS];
    Queue12* queue; /* what it was given to, and that queue's value once it's done */
    uint64_t value;
} List12;

typedef struct Fence12 {
    Dev12* dev;
    ID3D12Fence* f;
    uint64_t last; /* the highest value this side has asked for */
} Fence12;

/* Devices.
 *
 * An adapter has one Direct3D 12 device in a process, however often it's asked for, and it's gone
 * once the last reference to it or to anything made on it is. This is given to it to hold, so that
 * it's counted as gone when it is, whoever let go of it last, and so that what's done on it has one
 * lock, however many times it was asked for. */

typedef struct Gone {
    IUnknownVtbl* vtbl;
    volatile LONG refs;
    SRWLOCK lock;
} Gone;

static HRESULT STDMETHODCALLTYPE gone_query(IUnknown* self, REFIID iid, void** out) {
    *out = NULL;
    if (!IsEqualIID(iid, &IID_IUnknown)) return E_NOINTERFACE;
    IUnknown_AddRef(self);
    *out = self;
    return S_OK;
}

static ULONG STDMETHODCALLTYPE gone_add(IUnknown* self) { return (ULONG)InterlockedIncrement(&((Gone*)self)->refs); }

static ULONG STDMETHODCALLTYPE gone_release(IUnknown* self) {
    LONG left = InterlockedDecrement(&((Gone*)self)->refs);
    if (!left) {
        wm_free(self);
        wm_count(WM_DEVICES, -1);
    }
    return (ULONG)left;
}

static IUnknownVtbl gone_vtbl = {gone_query, gone_add, gone_release};
/* {3C1F4A52-7C0B-4B0E-9D6A-5E0C5B0F8E21} */
static const GUID gone_id = {0x3c1f4a52, 0x7c0b, 0x4b0e, {0x9d, 0x6a, 0x5e, 0x0c, 0x5b, 0x0f, 0x8e, 0x21}};
static SRWLOCK gone_lock = SRWLOCK_INIT;

/* Counts a device that isn't counted yet, and gives its lock, which is there while the device is. */
static HRESULT count_device(ID3D12Device* dev, SRWLOCK** lock) {
    IUnknown* there = NULL;
    UINT n = sizeof there;
    HRESULT hr = S_OK;
    AcquireSRWLockExclusive(&gone_lock);
    if (SUCCEEDED(ID3D12Device_GetPrivateData(dev, &gone_id, &n, &there)) && there) {
        *lock = &((Gone*)there)->lock;
        WM_RELEASE(there);
    } else {
        Gone* g = wm_alloc(sizeof *g);
        if (g) {
            g->vtbl = &gone_vtbl;
            g->refs = 1;
            InitializeSRWLock(&g->lock);
            *lock = &g->lock;
            wm_count(WM_DEVICES, 1);
            hr = ID3D12Device_SetPrivateDataInterface(dev, &gone_id, (IUnknown*)g);
            gone_release((IUnknown*)g);
        } else {
            hr = E_OUTOFMEMORY;
        }
    }
    ReleaseSRWLockExclusive(&gone_lock);
    return hr;
}

static Dev12* retain(Dev12* d) {
    InterlockedIncrement(&d->owners);
    return d;
}

int32_t wm12_device_drop(Dev12* d) {
    if (InterlockedDecrement(&d->owners)) return S_OK;
    WM_RELEASE(d->dev);
    wm_free(d);
    return S_OK;
}

int32_t wm12_device_again(Dev12* d) {
    retain(d);
    return S_OK;
}

/* On the software adapter, or on the one `luid` names. */
int32_t wm12_device_new(uint32_t software, int64_t luid, Dev12** out) {
    IDXGIFactory4* factory = NULL;
    IDXGIAdapter1* adapter = NULL;
    LUID id = {.LowPart = (DWORD)luid, .HighPart = (LONG)(luid >> 32)};
    *out = NULL;
    Dev12* d = wm_alloc(sizeof *d);
    if (!d) return E_OUTOFMEMORY;
    d->owners = 1;
    HRESULT hr = CreateDXGIFactory2(0, &IID_IDXGIFactory4, (void**)&factory);
    if (SUCCEEDED(hr))
        hr = software ? IDXGIFactory4_EnumWarpAdapter(factory, &IID_IDXGIAdapter1, (void**)&adapter)
                      : IDXGIFactory4_EnumAdapterByLuid(factory, id, &IID_IDXGIAdapter1, (void**)&adapter);
    if (SUCCEEDED(hr)) hr = D3D12CreateDevice((IUnknown*)adapter, D3D_FEATURE_LEVEL_11_0, &IID_ID3D12Device, (void**)&d->dev);
    WM_RELEASE(adapter);
    WM_RELEASE(factory);
    if (SUCCEEDED(hr)) hr = count_device(d->dev, &d->lock);
    if (FAILED(hr)) {
        wm12_device_drop(d);
        return hr;
    }
    *out = d;
    return S_OK;
}

int32_t wm12_device_status(Dev12* d) { return ID3D12Device_GetDeviceRemovedReason(d->dev); }

int32_t wm12_device_lose(Dev12* d) {
    ID3D12Device5* five = NULL;
    HRESULT hr = ID3D12Device_QueryInterface(d->dev, &IID_ID3D12Device5, (void**)&five);
    if (SUCCEEDED(hr)) ID3D12Device5_RemoveDevice(five);
    WM_RELEASE(five);
    return hr;
}

int64_t wm12_device_luid(Dev12* d) {
    LUID l = luid_of(d->dev);
    return ((int64_t)l.HighPart << 32) | l.LowPart;
}

void* wm12_device_raw(Dev12* d) { return d->dev; }

int64_t wm12_did(Dev12* d, uint32_t kind) {
    return kind < WM12_KINDS ? InterlockedCompareExchange64(&d->did[kind], 0, 0) : 0;
}

/* Fences. */

/* Waits on the CPU. A lost device's fences are at the highest value there is, so it ends for one. */
static HRESULT wait_for(ID3D12Fence* f, uint64_t value) {
    if (ID3D12Fence_GetCompletedValue(f) >= value) return S_OK;
    /* Without an event it returns once the value is reached. */
    return ID3D12Fence_SetEventOnCompletion(f, value, NULL);
}

static HRESULT adopt_fence(Dev12* d, ID3D12Fence* f, uint64_t last, Fence12** out) {
    Fence12* x = wm_alloc(sizeof *x);
    if (!x) {
        ID3D12Fence_Release(f);
        return E_OUTOFMEMORY;
    }
    x->dev = retain(d);
    x->f = f;
    x->last = last;
    *out = x;
    return S_OK;
}

int32_t wm12_fence_new(Dev12* d, uint64_t from, Fence12** out) {
    ID3D12Fence* f = NULL;
    *out = NULL;
    HRESULT hr = ID3D12Device_CreateFence(d->dev, from, D3D12_FENCE_FLAG_SHARED, &IID_ID3D12Fence, (void**)&f);
    return FAILED(hr) ? hr : adopt_fence(d, f, from, out);
}

int32_t wm12_fence_open(Dev12* d, uintptr_t handle, Fence12** out) {
    ID3D12Fence* f = NULL;
    *out = NULL;
    HRESULT hr = ID3D12Device_OpenSharedHandle(d->dev, (HANDLE)handle, &IID_ID3D12Fence, (void**)&f);
    return FAILED(hr) ? hr : adopt_fence(d, f, ID3D12Fence_GetCompletedValue(f), out);
}

int32_t wm12_fence_drop(Fence12* x) {
    WM_RELEASE(x->f);
    wm12_device_drop(x->dev);
    wm_free(x);
    return S_OK;
}

static HRESULT share(Dev12* d, ID3D12DeviceChild* what, uintptr_t* out) {
    HANDLE h = NULL;
    HRESULT hr = ID3D12Device_CreateSharedHandle(d->dev, what, NULL, GENERIC_ALL, NULL, &h);
    if (SUCCEEDED(hr)) wm_count(WM_HANDLES, 1);
    *out = (uintptr_t)h;
    return hr;
}

int32_t wm12_fence_handle(Fence12* x, uintptr_t* out) { return share(x->dev, (ID3D12DeviceChild*)x->f, out); }
uint64_t wm12_fence_done(Fence12* x) { return ID3D12Fence_GetCompletedValue(x->f); }
/* Whether the fence's device is still there, and the one that made it, which may be another's. */
int32_t wm12_fence_status(Fence12* x) {
    HRESULT hr = wm12_device_status(x->dev);
    return SUCCEEDED(hr) && wm12_fence_done(x) == UINT64_MAX ? DXGI_ERROR_DEVICE_REMOVED : hr;
}

/* A fence that went back would end a wait for a value it hasn't been at yet, or never end one. */
static HRESULT goes_up(Fence12* x, uint64_t value) {
    uint64_t done = ID3D12Fence_GetCompletedValue(x->f);
    if (done == UINT64_MAX) return wm12_device_status(x->dev);
    return value <= x->last || value <= done || value == UINT64_MAX ? E_INVALIDARG : S_OK;
}

int32_t wm12_fence_set(Fence12* x, uint64_t value) {
    AcquireSRWLockExclusive(x->dev->lock);
    HRESULT hr = goes_up(x, value);
    if (SUCCEEDED(hr)) hr = ID3D12Fence_Signal(x->f, value);
    if (SUCCEEDED(hr)) x->last = value;
    ReleaseSRWLockExclusive(x->dev->lock);
    return hr;
}

int32_t wm12_fence_event(Fence12* x, uint64_t value, uintptr_t event) {
    return ID3D12Fence_SetEventOnCompletion(x->f, value, (HANDLE)event);
}

/* Queues. */

int32_t wm12_queue_new(Dev12* d, uint32_t kind, Queue12** out) {
    static const D3D12_COMMAND_LIST_TYPE kinds[] = {D3D12_COMMAND_LIST_TYPE_DIRECT, D3D12_COMMAND_LIST_TYPE_COMPUTE,
                                                    D3D12_COMMAND_LIST_TYPE_COPY};
    static volatile LONG64 ids;
    *out = NULL;
    if (kind > 2) return E_INVALIDARG;
    Queue12* q = wm_alloc(sizeof *q);
    if (!q) return E_OUTOFMEMORY;
    q->owners = 1;
    q->dev = retain(d);
    q->kind = kinds[kind];
    q->id = (uint64_t)InterlockedIncrement64(&ids);
    D3D12_COMMAND_QUEUE_DESC desc = {.Type = q->kind};
    HRESULT hr = ID3D12Device_CreateCommandQueue(d->dev, &desc, &IID_ID3D12CommandQueue, (void**)&q->q);
    if (SUCCEEDED(hr)) hr = ID3D12Device_CreateFence(d->dev, 0, D3D12_FENCE_FLAG_NONE, &IID_ID3D12Fence, (void**)&q->fence);
    if (FAILED(hr)) {
        WM_RELEASE(q->q);
        wm12_device_drop(d);
        wm_free(q);
        return hr;
    }
    *out = q;
    return S_OK;
}

int32_t wm12_queue_drop(Queue12* q) {
    if (InterlockedDecrement(&q->owners)) return S_OK;
    /* What it was given has to be done before it goes. The lists keep it until then, so this only
     * waits for a signal or a wait that was asked for by itself. */
    wait_for(q->fence, q->value);
    WM_RELEASE(q->fence);
    WM_RELEASE(q->q);
    wm12_device_drop(q->dev);
    wm_free(q);
    return S_OK;
}

static HRESULT mark(Queue12* q) {
    HRESULT hr = ID3D12CommandQueue_Signal(q->q, q->fence, q->value + 1);
    if (SUCCEEDED(hr)) q->value++;
    return hr;
}

int32_t wm12_queue_idle(Queue12* q) {
    AcquireSRWLockExclusive(q->dev->lock);
    uint64_t value = q->value;
    ReleaseSRWLockExclusive(q->dev->lock);
    HRESULT hr = wait_for(q->fence, value);
    return SUCCEEDED(hr) ? wm12_device_status(q->dev) : hr;
}

/* Has the GPU set the fence once what the queue was given before is done. */
int32_t wm12_queue_signal(Queue12* q, Fence12* x, uint64_t value) {
    if (q->dev->dev != x->dev->dev) return E_INVALIDARG;
    AcquireSRWLockExclusive(q->dev->lock);
    HRESULT hr = goes_up(x, value);
    if (SUCCEEDED(hr)) hr = ID3D12CommandQueue_Signal(q->q, x->f, value);
    if (SUCCEEDED(hr)) x->last = value;
    if (SUCCEEDED(hr)) hr = mark(q);
    ReleaseSRWLockExclusive(q->dev->lock);
    return SUCCEEDED(hr) ? wm12_device_status(q->dev) : hr;
}

/* Has the GPU wait for the fence before it does what the queue is given after this. */
int32_t wm12_queue_wait(Queue12* q, Fence12* x, uint64_t value) {
    if (q->dev->dev != x->dev->dev) return E_INVALIDARG;
    AcquireSRWLockExclusive(q->dev->lock);
    HRESULT hr = ID3D12CommandQueue_Wait(q->q, x->f, value);
    if (SUCCEEDED(hr)) hr = mark(q);
    ReleaseSRWLockExclusive(q->dev->lock);
    return SUCCEEDED(hr) ? wm12_device_status(q->dev) : hr;
}

/* Has the GPU do what `q` is given after this only once `first` is done with what it has now. */
int32_t wm12_queue_after(Queue12* q, Queue12* first) {
    if (q->dev->dev != first->dev->dev || q == first) return E_INVALIDARG;
    AcquireSRWLockExclusive(q->dev->lock);
    HRESULT hr = ID3D12CommandQueue_Wait(q->q, first->fence, first->value);
    if (SUCCEEDED(hr)) {
        /* The first free place, or the oldest note. One that's forgotten only makes a list be
         * refused that wouldn't have to be. */
        size_t at = 0, room = sizeof q->after / sizeof q->after[0];
        while (at < room && q->after[at].queue && q->after[at].queue != first->id) at++;
        if (at == room) {
            memmove(q->after, q->after + 1, (room - 1) * sizeof q->after[0]);
            at = room - 1;
        }
        q->after[at] = (After){first->id, first->value};
    }
    ReleaseSRWLockExclusive(q->dev->lock);
    return SUCCEEDED(hr) ? wm12_device_status(q->dev) : hr;
}

void* wm12_queue_raw(Queue12* q) { return q->q; }

/* Textures, and the buffers that carry them to and from the CPU. */

int32_t wm12_res_drop(Res12* r) {
    if (InterlockedDecrement(&r->owners)) return S_OK;
    if (r->queue) wm12_queue_drop(r->queue);
    WM_RELEASE(r->views);
    WM_RELEASE(r->r);
    wm12_device_drop(r->dev);
    wm_free(r);
    return S_OK;
}

int32_t wm12_res_again(Res12* r) {
    InterlockedIncrement(&r->owners);
    return S_OK;
}

/* A resource of `d`, whose reference this takes over. */
static HRESULT adopt(Dev12* d, ID3D12Resource* it, int kind, int shared, Res12** out) {
    D3D12_RESOURCE_DESC desc = desc_of(it);
    HRESULT hr = S_OK;
    Res12* r = wm_alloc(sizeof *r);
    if (!r) {
        ID3D12Resource_Release(it);
        return E_OUTOFMEMORY;
    }
    r->owners = 1;
    r->dev = retain(d);
    r->r = it;
    r->kind = kind;
    r->shared = shared;
    r->width = (uint32_t)desc.Width;
    r->height = desc.Height;
    r->format = desc.Format;
    r->planes = desc.Format == DXGI_FORMAT_NV12 ? 2 : 1;
    r->state = D3D12_RESOURCE_STATE_COMMON;
    if (kind == TEXTURE12 && (desc.Flags & D3D12_RESOURCE_FLAG_ALLOW_RENDER_TARGET) && r->planes == 1) {
        D3D12_DESCRIPTOR_HEAP_DESC heap = {.Type = D3D12_DESCRIPTOR_HEAP_TYPE_RTV, .NumDescriptors = 1};
        hr = ID3D12Device_CreateDescriptorHeap(d->dev, &heap, &IID_ID3D12DescriptorHeap, (void**)&r->views);
        if (SUCCEEDED(hr))
            ID3D12Device_CreateRenderTargetView(d->dev, it, NULL, view_of(r->views));
    }
    if (FAILED(hr)) {
        wm12_res_drop(r);
        return hr;
    }
    *out = r;
    return S_OK;
}

static D3D12_RESOURCE_DESC texture_desc(uint32_t width, uint32_t height, uint32_t format) {
    D3D12_RESOURCE_DESC desc = {.Dimension = D3D12_RESOURCE_DIMENSION_TEXTURE2D,
                                .Width = width,
                                .Height = height,
                                .DepthOrArraySize = 1,
                                .MipLevels = 1,
                                .Format = (DXGI_FORMAT)format,
                                .SampleDesc = {1, 0},
                                .Flags = D3D12_RESOURCE_FLAG_ALLOW_RENDER_TARGET};
    return desc;
}

static HRESULT size_ok(uint32_t width, uint32_t height, uint32_t format) {
    if (!width || !height || width > D3D12_REQ_TEXTURE2D_U_OR_V_DIMENSION || height > D3D12_REQ_TEXTURE2D_U_OR_V_DIMENSION)
        return E_INVALIDARG;
    return format == DXGI_FORMAT_NV12 && ((width | height) & 1) ? E_INVALIDARG : S_OK;
}

int32_t wm12_texture_new(Dev12* d, uint32_t width, uint32_t height, uint32_t format, uint32_t shared, Res12** out) {
    D3D12_HEAP_PROPERTIES heap = {.Type = D3D12_HEAP_TYPE_DEFAULT};
    D3D12_RESOURCE_DESC desc = texture_desc(width, height, format);
    ID3D12Resource* it = NULL;
    *out = NULL;
    HRESULT hr = size_ok(width, height, format);
    if (FAILED(hr)) return hr;
    hr = ID3D12Device_CreateCommittedResource(d->dev, &heap, shared ? D3D12_HEAP_FLAG_SHARED : D3D12_HEAP_FLAG_NONE, &desc,
                                              D3D12_RESOURCE_STATE_COMMON, NULL, &IID_ID3D12Resource, (void**)&it);
    return FAILED(hr) ? hr : adopt(d, it, TEXTURE12, (int)shared, out);
}

int32_t wm12_texture_open(Dev12* d, uintptr_t handle, Res12** out) {
    ID3D12Resource* it = NULL;
    *out = NULL;
    HRESULT hr = ID3D12Device_OpenSharedHandle(d->dev, (HANDLE)handle, &IID_ID3D12Resource, (void**)&it);
    if (FAILED(hr)) return hr;
    D3D12_RESOURCE_DESC desc = desc_of(it);
    if (desc.Dimension != D3D12_RESOURCE_DIMENSION_TEXTURE2D) {
        ID3D12Resource_Release(it);
        return E_INVALIDARG;
    }
    return adopt(d, it, TEXTURE12, 1, out);
}

/* A buffer that holds a texture of this shape: one the CPU fills, or one it reads. */
int32_t wm12_buffer_new(Dev12* d, uint32_t width, uint32_t height, uint32_t format, uint32_t readback, Res12** out) {
    D3D12_HEAP_PROPERTIES heap = {.Type = readback ? D3D12_HEAP_TYPE_READBACK : D3D12_HEAP_TYPE_UPLOAD};
    D3D12_RESOURCE_DESC shape = texture_desc(width, height, format);
    D3D12_PLACED_SUBRESOURCE_FOOTPRINT at[2] = {0};
    UINT rows[2] = {0};
    UINT64 row_bytes[2] = {0}, bytes = 0;
    UINT planes = format == DXGI_FORMAT_NV12 ? 2 : 1;
    ID3D12Resource* it = NULL;
    Res12* r = NULL;
    *out = NULL;
    HRESULT hr = size_ok(width, height, format);
    if (FAILED(hr)) return hr;
    ID3D12Device_GetCopyableFootprints(d->dev, &shape, 0, planes, 0, at, rows, row_bytes, &bytes);
    if (bytes == UINT64_MAX) return E_INVALIDARG;
    D3D12_RESOURCE_DESC desc = {.Dimension = D3D12_RESOURCE_DIMENSION_BUFFER,
                                .Width = bytes,
                                .Height = 1,
                                .DepthOrArraySize = 1,
                                .MipLevels = 1,
                                .SampleDesc = {1, 0},
                                .Layout = D3D12_TEXTURE_LAYOUT_ROW_MAJOR};
    hr = ID3D12Device_CreateCommittedResource(d->dev, &heap, D3D12_HEAP_FLAG_NONE, &desc,
                                              readback ? D3D12_RESOURCE_STATE_COPY_DEST : D3D12_RESOURCE_STATE_GENERIC_READ,
                                              NULL, &IID_ID3D12Resource, (void**)&it);
    if (SUCCEEDED(hr)) hr = adopt(d, it, readback ? READBACK12 : UPLOAD12, 0, &r);
    if (FAILED(hr)) return hr;
    r->width = width;
    r->height = height;
    r->format = (DXGI_FORMAT)format;
    r->planes = planes;
    r->bytes = bytes;
    memcpy(r->at, at, sizeof at);
    memcpy(r->rows, rows, sizeof rows);
    memcpy(r->row_bytes, row_bytes, sizeof row_bytes);
    *out = r;
    return S_OK;
}

void wm12_res_facts(Res12* r, uint32_t* out) {
    out[0] = r->width;
    out[1] = r->height;
    out[2] = r->format;
    AcquireSRWLockShared(r->dev->lock);
    out[3] = r->state;
    ReleaseSRWLockShared(r->dev->lock);
}

void* wm12_res_raw(Res12* r) { return r->r; }
int32_t wm12_res_handle(Res12* r, uintptr_t* out) {
    *out = 0;
    return r->shared ? share(r->dev, (ID3D12DeviceChild*)r->r, out) : DXGI_ERROR_INVALID_CALL;
}

/* Whether the GPU is done with everything that was submitted with it. */
static int done_with(Res12* r) { return !r->queue || ID3D12Fence_GetCompletedValue(r->queue->fence) >= r->value; }

/* Moves rows with nothing between them to or from a buffer. NV12's planes follow each other. */
static HRESULT rows(Res12* r, uint8_t* bytes, size_t n, int out) {
    uint8_t* mem = NULL;
    size_t want = 0;
    for (UINT p = 0; p < r->planes; p++) want += (size_t)r->rows[p] * (size_t)r->row_bytes[p];
    if (n != want) return E_INVALIDARG;
    HRESULT hr = wm12_device_status(r->dev);
    if (FAILED(hr)) return hr;
    /* The copy takes a while, so others don't wait for it with the lock: what they'd do is refused. */
    AcquireSRWLockExclusive(r->dev->lock);
    int ready = done_with(r) && (out ? r->filled : !r->in_hand);
    r->in_hand += ready;
    ReleaseSRWLockExclusive(r->dev->lock);
    if (!ready) return DXGI_ERROR_INVALID_CALL;
    D3D12_RANGE none = {0, 0}, all = {0, (SIZE_T)r->bytes};
    hr = ID3D12Resource_Map(r->r, 0, out ? &all : &none, (void**)&mem);
    for (UINT p = 0; SUCCEEDED(hr) && p < r->planes; p++) {
        for (UINT y = 0; y < r->rows[p]; y++) {
            uint8_t* row = mem + r->at[p].Offset + (size_t)y * r->at[p].Footprint.RowPitch;
            if (out)
                memcpy(bytes, row, (size_t)r->row_bytes[p]);
            else
                memcpy(row, bytes, (size_t)r->row_bytes[p]);
            bytes += r->row_bytes[p];
        }
    }
    if (SUCCEEDED(hr)) ID3D12Resource_Unmap(r->r, 0, out ? &none : &all);
    AcquireSRWLockExclusive(r->dev->lock);
    r->in_hand--;
    ReleaseSRWLockExclusive(r->dev->lock);
    return hr;
}

int32_t wm12_buffer_write(Res12* r, const uint8_t* bytes, size_t n) { return rows(r, (uint8_t*)bytes, n, 0); }
int32_t wm12_buffer_read(Res12* r, uint8_t* out, size_t n) { return rows(r, out, n, 1); }

/* Lists of commands. */

static void forget(List12* c) {
    for (size_t i = 0; i < c->n; i++) {
        if (c->uses[i].old) wm12_queue_drop(c->uses[i].old);
        wm12_res_drop(c->uses[i].r);
    }
    c->n = 0;
    ZeroMemory(c->did, sizeof c->did);
    if (c->queue) wm12_queue_drop(c->queue);
    c->queue = NULL;
}

int32_t wm12_list_drop(List12* c) {
    /* Its memory, and what it uses, are the GPU's until it's done. */
    if (c->queue) wait_for(c->queue->fence, c->value);
    WM_RELEASE(c->list);
    WM_RELEASE(c->before);
    WM_RELEASE(c->memory);
    WM_RELEASE(c->memory_before);
    forget(c);
    wm_free(c->uses);
    wm12_device_drop(c->dev);
    wm_free(c);
    return S_OK;
}

static HRESULT list_parts(List12* c, ID3D12CommandAllocator** memory, ID3D12GraphicsCommandList** list) {
    HRESULT hr = ID3D12Device_CreateCommandAllocator(c->dev->dev, c->kind, &IID_ID3D12CommandAllocator, (void**)memory);
    if (SUCCEEDED(hr))
        hr = ID3D12Device_CreateCommandList(c->dev->dev, 0, c->kind, *memory, NULL, &IID_ID3D12GraphicsCommandList,
                                            (void**)list);
    return SUCCEEDED(hr) ? ID3D12GraphicsCommandList_Close(*list) : hr;
}

int32_t wm12_list_new(Queue12* q, List12** out) {
    *out = NULL;
    List12* c = wm_alloc(sizeof *c);
    if (!c) return E_OUTOFMEMORY;
    c->dev = retain(q->dev);
    c->kind = q->kind;
    HRESULT hr = list_parts(c, &c->memory, &c->list);
    if (SUCCEEDED(hr)) hr = list_parts(c, &c->memory_before, &c->before);
    if (FAILED(hr)) {
        wm12_list_drop(c);
        return hr;
    }
    *out = c;
    return S_OK;
}

/* Starts it over. Its memory can't be taken back while the GPU reads it. */
int32_t wm12_list_begin(List12* c) {
    HRESULT hr = wm12_device_status(c->dev);
    if (FAILED(hr)) return hr;
    if (c->phase == OPEN12) return DXGI_ERROR_INVALID_CALL;
    if (c->queue && ID3D12Fence_GetCompletedValue(c->queue->fence) < c->value) return DXGI_ERROR_INVALID_CALL;
    forget(c);
    c->phase = IDLE12;
    hr = ID3D12CommandAllocator_Reset(c->memory);
    if (SUCCEEDED(hr)) hr = ID3D12GraphicsCommandList_Reset(c->list, c->memory, NULL);
    if (SUCCEEDED(hr)) c->phase = OPEN12;
    return hr;
}

/* Waits until the GPU is done with it. */
int32_t wm12_list_wait(List12* c) {
    if (!c->queue) return DXGI_ERROR_INVALID_CALL;
    HRESULT hr = wait_for(c->queue->fence, c->value);
    return SUCCEEDED(hr) ? wm12_device_status(c->dev) : hr;
}

/* Whether a list of this kind can bring a texture into this state, or out of it again. */
static int knows(D3D12_COMMAND_LIST_TYPE kind, D3D12_RESOURCE_STATES state) {
    D3D12_RESOURCE_STATES all = D3D12_RESOURCE_STATE_COPY_SOURCE | D3D12_RESOURCE_STATE_COPY_DEST;
    if (kind != D3D12_COMMAND_LIST_TYPE_COPY) all |= D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE;
    if (kind == D3D12_COMMAND_LIST_TYPE_DIRECT)
        all |= D3D12_RESOURCE_STATE_PIXEL_SHADER_RESOURCE | D3D12_RESOURCE_STATE_RENDER_TARGET;
    return (state & ~all) == 0;
}

static void barrier(ID3D12GraphicsCommandList* list, Res12* r, D3D12_RESOURCE_STATES from, D3D12_RESOURCE_STATES to) {
    D3D12_RESOURCE_BARRIER b = {.Type = D3D12_RESOURCE_BARRIER_TYPE_TRANSITION,
                                .Transition = {.pResource = r->r,
                                               .Subresource = D3D12_RESOURCE_BARRIER_ALL_SUBRESOURCES,
                                               .StateBefore = from,
                                               .StateAfter = to}};
    ID3D12GraphicsCommandList_ResourceBarrier(list, 1, &b);
}

/* Notes that the list uses `r`, brings a texture into `state`, and keeps it until the list is done. */
static HRESULT need(List12* c, Res12* r, D3D12_RESOURCE_STATES state, Use12** out) {
    if (c->phase != OPEN12) return DXGI_ERROR_INVALID_CALL;
    if (r->dev->dev != c->dev->dev) return E_INVALIDARG;
    if (r->kind == TEXTURE12 && !knows(c->kind, state)) return DXGI_ERROR_INVALID_CALL;
    Use12* u = NULL;
    for (size_t i = 0; i < c->n && !u; i++)
        if (c->uses[i].r == r) u = &c->uses[i];
    if (!u) {
        if (c->n == c->room) {
            size_t room = c->room ? c->room * 2 : 16;
            Use12* more = wm_alloc(room * sizeof *more);
            if (!more) return E_OUTOFMEMORY;
            if (c->n) memcpy(more, c->uses, c->n * sizeof *more);
            wm_free(c->uses);
            c->uses = more;
            c->room = room;
        }
        u = &c->uses[c->n++];
        wm12_res_again(r);
        *u = (Use12){.r = r, .first = state, .now = state};
    } else if (r->kind == TEXTURE12 && u->now != state) {
        barrier(c->list, r, u->now, state);
        c->did[WM12_BARRIERS]++;
        u->now = state;
    }
    if (out) *out = u;
    return S_OK;
}

/* Brings a texture into a state: 0 to 4 for d3d12.calx's State. */
int32_t wm12_list_to(List12* c, Res12* r, uint32_t state) {
    D3D12_RESOURCE_STATES states[] = {D3D12_RESOURCE_STATE_COMMON, D3D12_RESOURCE_STATE_COPY_SOURCE,
                                      D3D12_RESOURCE_STATE_COPY_DEST, D3D12_RESOURCE_STATE_RENDER_TARGET,
                                      D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE};
    if (state > 4 || r->kind != TEXTURE12) return E_INVALIDARG;
    if (state == 4 && c->kind == D3D12_COMMAND_LIST_TYPE_DIRECT) states[4] |= D3D12_RESOURCE_STATE_PIXEL_SHADER_RESOURCE;
    if (state == 3 && !r->views) return E_INVALIDARG;
    return need(c, r, states[state], NULL);
}

static D3D12_TEXTURE_COPY_LOCATION place(Res12* r, UINT plane) {
    D3D12_TEXTURE_COPY_LOCATION at = {.pResource = r->r};
    if (r->kind == TEXTURE12) {
        at.Type = D3D12_TEXTURE_COPY_TYPE_SUBRESOURCE_INDEX;
        at.SubresourceIndex = plane;
    } else {
        at.Type = D3D12_TEXTURE_COPY_TYPE_PLACED_FOOTPRINT;
        at.PlacedFootprint = r->at[plane];
    }
    return at;
}

/* Copies all of a texture into another, out of a buffer the CPU filled, or into one it reads. */
int32_t wm12_list_copy(List12* c, Res12* into, Res12* from) {
    Use12* u = NULL;
    if (from == into || from->kind == READBACK12 || into->kind == UPLOAD12 || (from->kind != TEXTURE12 && into->kind != TEXTURE12) ||
        from->width != into->width || from->height != into->height || from->format != into->format)
        return E_INVALIDARG;
    HRESULT hr = need(c, from, D3D12_RESOURCE_STATE_COPY_SOURCE, NULL);
    if (SUCCEEDED(hr)) hr = need(c, into, D3D12_RESOURCE_STATE_COPY_DEST, &u);
    if (FAILED(hr)) return hr;
    for (UINT p = 0; p < from->planes; p++) {
        D3D12_TEXTURE_COPY_LOCATION a = place(into, p), b = place(from, p);
        ID3D12GraphicsCommandList_CopyTextureRegion(c->list, &a, 0, 0, 0, &b, NULL);
    }
    u->filled = 1;
    c->did[from->kind == UPLOAD12 ? WM12_UP : into->kind == READBACK12 ? WM12_DOWN : WM12_ACROSS]++;
    return S_OK;
}

/* Fills a texture, or one rectangle of it, with a colour. Only the direct queue draws. */
int32_t wm12_list_clear(List12* c, Res12* r, const float* colour, const int32_t* rect) {
    if (r->kind != TEXTURE12 || !r->views) return E_INVALIDARG;
    if (rect && (rect[0] < 0 || rect[1] < 0 || rect[2] <= rect[0] || rect[3] <= rect[1] || (uint32_t)rect[2] > r->width ||
                 (uint32_t)rect[3] > r->height))
        return E_INVALIDARG;
    HRESULT hr = need(c, r, D3D12_RESOURCE_STATE_RENDER_TARGET, NULL);
    if (FAILED(hr)) return hr;
    ID3D12GraphicsCommandList_ClearRenderTargetView(c->list, view_of(r->views), colour, rect ? 1 : 0, (const D3D12_RECT*)rect);
    c->did[WM12_CLEARED]++;
    return S_OK;
}

/* Ends the recording. What another API uses too, and what the copy queue used, is brought back to
 * the common state, which is where Direct3D 11 and every other queue take it from. */
int32_t wm12_list_finish(List12* c) {
    if (c->phase != OPEN12) return DXGI_ERROR_INVALID_CALL;
    for (size_t i = 0; i < c->n; i++) {
        Use12* u = &c->uses[i];
        if (u->r->kind != TEXTURE12 || u->now == D3D12_RESOURCE_STATE_COMMON) continue;
        if (!u->r->shared && c->kind != D3D12_COMMAND_LIST_TYPE_COPY) continue;
        barrier(c->list, u->r, u->now, D3D12_RESOURCE_STATE_COMMON);
        c->did[WM12_BARRIERS]++;
        u->now = D3D12_RESOURCE_STATE_COMMON;
    }
    HRESULT hr = ID3D12GraphicsCommandList_Close(c->list);
    c->phase = SUCCEEDED(hr) ? CLOSED12 : IDLE12;
    return hr;
}

/* Whether a queue can take a texture that's in this state. For the one that only copies, the states
 * of copying are its own and not those the others leave a texture in, so it has to be in none. Its own
 * lists all end that way. */
static int takes(D3D12_COMMAND_LIST_TYPE kind, D3D12_RESOURCE_STATES state) {
    return kind == D3D12_COMMAND_LIST_TYPE_COPY ? state == D3D12_RESOURCE_STATE_COMMON : knows(kind, state);
}

/* Whether what another queue does with `r` is sure to be over when `q` gets to it. */
static int in_order(Queue12* q, Res12* r) {
    if (!r->queue || r->queue == q || done_with(r)) return 1;
    for (size_t i = 0; i < sizeof q->after / sizeof q->after[0]; i++)
        if (q->after[i].queue == r->queue->id && q->after[i].value >= r->value) return 1;
    return 0;
}

static HRESULT submit(Queue12* q, List12* c) {
    ID3D12CommandList* run[2];
    UINT n = 0;
    int64_t brought = 0;
    /* Everything is looked at before anything is changed, so a list that's refused can be submitted
     * again once what's wrong is put right. */
    for (size_t i = 0; i < c->n; i++) {
        Use12* u = &c->uses[i];
        if (!in_order(q, u->r) || u->r->in_hand) return DXGI_ERROR_INVALID_CALL;
        if (u->r->kind != TEXTURE12) continue;
        if (!takes(q->kind, u->r->state)) return DXGI_ERROR_INVALID_CALL;
        if (u->r->state != u->first) brought++;
    }
    if (brought) {
        HRESULT hr = ID3D12CommandAllocator_Reset(c->memory_before);
        if (SUCCEEDED(hr)) hr = ID3D12GraphicsCommandList_Reset(c->before, c->memory_before, NULL);
        if (FAILED(hr)) return hr;
        for (size_t i = 0; i < c->n; i++) {
            Use12* u = &c->uses[i];
            if (u->r->kind == TEXTURE12 && u->r->state != u->first) barrier(c->before, u->r, u->r->state, u->first);
        }
        hr = ID3D12GraphicsCommandList_Close(c->before);
        if (FAILED(hr)) return hr;
        run[n++] = (ID3D12CommandList*)c->before;
    }
    run[n++] = (ID3D12CommandList*)c->list;
    ID3D12CommandQueue_ExecuteCommandLists(q->q, n, run);
    c->phase = GONE12;
    HRESULT hr = mark(q);
    if (FAILED(hr)) return hr;
    InterlockedIncrement(&q->owners);
    c->queue = q;
    c->value = q->value;
    for (size_t i = 0; i < c->n; i++) {
        Use12* u = &c->uses[i];
        Res12* r = u->r;
        if (r->kind == TEXTURE12) r->state = u->now;
        if (u->filled) r->filled = 1;
        if (r->queue != q) {
            InterlockedIncrement(&q->owners);
            /* The last hold on a queue waits for it, which mustn't be with the lock held. */
            u->old = r->queue;
            r->queue = q;
        }
        r->value = q->value;
    }
    c->did[WM12_BARRIERS] += brought;
    for (int k = 0; k < WM12_KINDS; k++) InterlockedExchangeAdd64(&c->dev->did[k], c->did[k]);
    return wm12_device_status(c->dev);
}

/* Gives a finished list to a queue of its kind, once. */
int32_t wm12_queue_submit(Queue12* q, List12* c) {
    if (q->dev->dev != c->dev->dev) return E_INVALIDARG;
    if (c->phase != CLOSED12 || c->kind != q->kind) return DXGI_ERROR_INVALID_CALL;
    HRESULT hr = wm12_device_status(c->dev);
    if (FAILED(hr)) return hr;
    AcquireSRWLockExclusive(c->dev->lock);
    hr = submit(q, c);
    ReleaseSRWLockExclusive(c->dev->lock);
    return hr;
}
