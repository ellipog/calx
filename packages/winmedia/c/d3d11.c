/* Direct3D 11: devices, textures, sharing with a keyed mutex or a fence, reading back, and the
 * passes in shaders.hlsl. d3d11.calx wraps it.
 *
 * Direct3D 11 leaves most mistakes to its debug layer, which few machines have. So the order of the
 * calls is kept here: a texture that's mapped, or whose mutex this device doesn't hold, is refused
 * with DXGI_ERROR_INVALID_CALL before Direct3D sees it. A call on the context gives no error of its
 * own, so each one here starts and ends by asking whether the device is still there. */
#include "wm11.h"
#include "shaders.h"
#include <d3d11on12.h>
#include <d3d12.h>
#include <dxgi1_6.h>

/* Adapters. */

typedef struct Adapter11 {
    int64_t luid;
    uint64_t memory;
    uint32_t vendor, device, software, reserved;
} Adapter11;

static int64_t luid_number(LUID l) { return ((int64_t)l.HighPart << 32) | l.LowPart; }

/* The adapter at `at`, or DXGI_ERROR_NOT_FOUND past the last. */
int32_t wm11_adapter(uint32_t at, Adapter11* out, uint8_t* name, size_t room, size_t* name_len) {
    IDXGIFactory1* factory = NULL;
    IDXGIAdapter1* adapter = NULL;
    *name_len = 0;
    HRESULT hr = CreateDXGIFactory1(&IID_IDXGIFactory1, (void**)&factory);
    if (SUCCEEDED(hr)) hr = IDXGIFactory1_EnumAdapters1(factory, at, &adapter);
    DXGI_ADAPTER_DESC1 desc;
    if (SUCCEEDED(hr)) hr = IDXGIAdapter1_GetDesc1(adapter, &desc);
    if (SUCCEEDED(hr)) {
        ZeroMemory(out, sizeof *out);
        out->luid = luid_number(desc.AdapterLuid);
        out->memory = desc.DedicatedVideoMemory;
        out->vendor = desc.VendorId;
        out->device = desc.DeviceId;
        out->software = (desc.Flags & DXGI_ADAPTER_FLAG_SOFTWARE) != 0;
        int n = WideCharToMultiByte(CP_UTF8, 0, desc.Description, -1, (char*)name, (int)room, NULL, NULL);
        *name_len = n > 0 ? (size_t)n - 1 : 0;
    }
    WM_RELEASE(adapter);
    WM_RELEASE(factory);
    return hr;
}

static HRESULT find_adapter(int64_t luid, IDXGIAdapter1** out) {
    IDXGIFactory1* factory = NULL;
    *out = NULL;
    HRESULT hr = CreateDXGIFactory1(&IID_IDXGIFactory1, (void**)&factory);
    for (UINT i = 0; SUCCEEDED(hr); i++) {
        IDXGIAdapter1* a = NULL;
        DXGI_ADAPTER_DESC1 desc;
        hr = IDXGIFactory1_EnumAdapters1(factory, i, &a);
        if (SUCCEEDED(hr) && SUCCEEDED(IDXGIAdapter1_GetDesc1(a, &desc)) && luid_number(desc.AdapterLuid) == luid) {
            *out = a;
            break;
        }
        WM_RELEASE(a);
    }
    WM_RELEASE(factory);
    return hr;
}

/* Devices. */

Dev11* wm11_retain(Dev11* d) {
    InterlockedIncrement(&d->owners);
    return d;
}

int32_t wm11_device_drop(Dev11* d) {
    if (InterlockedDecrement(&d->owners)) return S_OK;
    WM_RELEASE(d->corner);
    WM_RELEASE(d->compose);
    WM_RELEASE(d->luma);
    WM_RELEASE(d->chroma);
    WM_RELEASE(d->look);
    WM_RELEASE(d->matrix);
    WM_RELEASE(d->mixing);
    if (d->ctx && SUCCEEDED(wm11_device_status(d))) {
        /* Release what an active context still holds. On a removed 11-on-12 device
         * even flushing can crash. Release its interfaces without queuing more work. */
        ID3D11DeviceContext1_ClearState(d->ctx);
        if (SUCCEEDED(wm11_device_status(d))) ID3D11DeviceContext1_Flush(d->ctx);
    }
    WM_RELEASE(d->ctx4);
    WM_RELEASE(d->ctx);
    WM_RELEASE(d->lock);
    WM_RELEASE(d->dev1);
    WM_RELEASE(d->dev5);
    ULONG left = d->dev ? ID3D11Device_Release(d->dev) : 0;
    WM_RELEASE(d->under);
    wm_free(d);
    if (left == 0) wm_count(WM_DEVICES, -1);
    return S_OK;
}

/* A Direct3D 12 device with its queue on the software adapter, and a Direct3D 11 one over it. Only
 * Direct3D 12 can be told to lose its device, so this is the one a test can lose for real. */
static HRESULT device_on_12(Dev11* d, ID3D11DeviceContext** ctx) {
    IDXGIFactory4* factory = NULL;
    IDXGIAdapter1* warp = NULL;
    ID3D12Device* under = NULL;
    ID3D12CommandQueue* queue = NULL;
    D3D12_COMMAND_QUEUE_DESC desc = {.Type = D3D12_COMMAND_LIST_TYPE_DIRECT};
    HRESULT hr = CreateDXGIFactory2(0, &IID_IDXGIFactory4, (void**)&factory);
    if (SUCCEEDED(hr)) hr = IDXGIFactory4_EnumWarpAdapter(factory, &IID_IDXGIAdapter1, (void**)&warp);
    if (SUCCEEDED(hr)) hr = D3D12CreateDevice((IUnknown*)warp, D3D_FEATURE_LEVEL_11_0, &IID_ID3D12Device, (void**)&under);
    if (SUCCEEDED(hr)) hr = ID3D12Device_CreateCommandQueue(under, &desc, &IID_ID3D12CommandQueue, (void**)&queue);
    if (SUCCEEDED(hr))
        hr = D3D11On12CreateDevice((IUnknown*)under, D3D11_CREATE_DEVICE_BGRA_SUPPORT, NULL, 0, (IUnknown**)&queue, 1, 0,
                                   &d->dev, ctx, NULL);
    if (SUCCEEDED(hr)) {
        d->under = (IUnknown*)under;
        under = NULL;
    }
    WM_RELEASE(queue);
    WM_RELEASE(under);
    WM_RELEASE(warp);
    WM_RELEASE(factory);
    return hr;
}

/* `kind` is 0 for the software adapter, 1 for the adapter `luid`, 2 for the system's first one, and 3
 * for the software adapter by way of Direct3D 12. */
int32_t wm11_device_new(int32_t kind, int64_t luid, Dev11** out) {
    static const D3D_FEATURE_LEVEL levels[] = {D3D_FEATURE_LEVEL_11_1, D3D_FEATURE_LEVEL_11_0};
    UINT flags = D3D11_CREATE_DEVICE_BGRA_SUPPORT;
    IDXGIAdapter1* adapter = NULL;
    ID3D11DeviceContext* ctx = NULL;
    HRESULT hr = S_OK;
    *out = NULL;
    Dev11* d = wm_alloc(sizeof *d);
    if (!d) return E_OUTOFMEMORY;
    d->owners = 1;
    wm_count(WM_DEVICES, 1);
    if (kind == 1) hr = find_adapter(luid, &adapter);
    if (kind == 3) {
        hr = device_on_12(d, &ctx);
    } else if (SUCCEEDED(hr)) {
        D3D_DRIVER_TYPE type = kind == 0   ? D3D_DRIVER_TYPE_WARP
                               : kind == 1 ? D3D_DRIVER_TYPE_UNKNOWN
                                           : D3D_DRIVER_TYPE_HARDWARE;
        /* Media Foundation wants a device made for video. A GPU whose driver has none refuses that. */
        hr = kind == 0 ? E_NOTIMPL
                       : D3D11CreateDevice((IDXGIAdapter*)adapter, type, NULL, flags | D3D11_CREATE_DEVICE_VIDEO_SUPPORT, levels, 2,
                                           D3D11_SDK_VERSION, &d->dev, NULL, &ctx);
        if (FAILED(hr))
            hr = D3D11CreateDevice((IDXGIAdapter*)adapter, type, NULL, flags, levels, 2, D3D11_SDK_VERSION, &d->dev, NULL,
                                   &ctx);
    }
    WM_RELEASE(adapter);
    if (SUCCEEDED(hr)) hr = ID3D11DeviceContext_QueryInterface(ctx, &IID_ID3D11DeviceContext1, (void**)&d->ctx);
    if (SUCCEEDED(hr)) hr = ID3D11Device_QueryInterface(d->dev, &IID_ID3D11Device1, (void**)&d->dev1);
    /* The encoder and the capture use one device from their own threads. */
    if (SUCCEEDED(hr)) hr = ID3D11DeviceContext_QueryInterface(ctx, &IID_ID3D11Multithread, (void**)&d->lock);
    if (SUCCEEDED(hr)) {
        ID3D11Multithread_SetMultithreadProtected(d->lock, TRUE);
        d->level = ID3D11Device_GetFeatureLevel(d->dev);
        if (SUCCEEDED(ID3D11Device_QueryInterface(d->dev, &IID_ID3D11Device5, (void**)&d->dev5)))
            ID3D11DeviceContext_QueryInterface(ctx, &IID_ID3D11DeviceContext4, (void**)&d->ctx4);
        IDXGIDevice* dxgi = NULL;
        IDXGIAdapter* on = NULL;
        DXGI_ADAPTER_DESC desc;
        hr = ID3D11Device_QueryInterface(d->dev, &IID_IDXGIDevice, (void**)&dxgi);
        if (SUCCEEDED(hr)) hr = IDXGIDevice_GetAdapter(dxgi, &on);
        if (SUCCEEDED(hr)) hr = IDXGIAdapter_GetDesc(on, &desc);
        if (SUCCEEDED(hr)) d->adapter = desc.AdapterLuid;
        WM_RELEASE(on);
        WM_RELEASE(dxgi);
    }
    WM_RELEASE(ctx);
    if (FAILED(hr)) {
        wm11_device_drop(d);
        return hr;
    }
    *out = d;
    return S_OK;
}

int32_t wm11_device_share(Dev11* d) {
    wm11_retain(d);
    return S_OK;
}

int32_t wm11_device_status(Dev11* d) {
    HRESULT hr = ID3D11Device_GetDeviceRemovedReason(d->dev);
    /* On a losable device, Direct3D 12 can know about removal before the 11 context does. */
    if (SUCCEEDED(hr) && d->under) hr = ID3D12Device_GetDeviceRemovedReason((ID3D12Device*)d->under);
    return hr;
}

/* Loses the device, as unplugging the GPU would. Only one made by way of Direct3D 12 can be. */
int32_t wm11_device_lose(Dev11* d) {
    ID3D12Device5* under = NULL;
    if (!d->under) return DXGI_ERROR_UNSUPPORTED;
    HRESULT hr = IUnknown_QueryInterface(d->under, &IID_ID3D12Device5, (void**)&under);
    if (SUCCEEDED(hr)) ID3D12Device5_RemoveDevice(under);
    WM_RELEASE(under);
    return hr;
}

int64_t wm11_device_luid(Dev11* d) { return luid_number(d->adapter); }
uint32_t wm11_device_level(Dev11* d) { return d->level; }
void* wm11_device_raw(Dev11* d) { return d->dev; }
int64_t wm11_moves(Dev11* d, uint32_t kind) {
    return kind < 4 ? InterlockedCompareExchange64(&d->moves[kind], 0, 0) : 0;
}

static void moved(Dev11* d, int kind) { InterlockedIncrement64(&d->moves[kind]); }

int32_t wm11_flush(Dev11* d) {
    HRESULT hr = wm11_device_status(d);
    if (FAILED(hr)) return hr;
    ID3D11DeviceContext1_Flush(d->ctx);
    return wm11_device_status(d);
}

/* Textures. */

Tex11* wm11_texture_retain(Tex11* t) {
    InterlockedIncrement(&t->owners);
    return t;
}

int32_t wm11_texture_again(Tex11* t) {
    wm11_texture_retain(t);
    return S_OK;
}

int32_t wm11_texture_drop(Tex11* t) {
    if (InterlockedDecrement(&t->owners)) return S_OK;
    if (t->mapped) ID3D11DeviceContext1_Unmap(t->dev->ctx, (ID3D11Resource*)t->tex, 0);
    if (t->held) IDXGIKeyedMutex_ReleaseSync(t->mutex, t->key);
    WM_RELEASE(t->plane[0]);
    WM_RELEASE(t->plane[1]);
    WM_RELEASE(t->seen);
    WM_RELEASE(t->mutex);
    WM_RELEASE(t->tex);
    wm11_device_drop(t->dev);
    wm_free(t);
    return S_OK;
}

int32_t wm11_adopt(Dev11* d, ID3D11Texture2D* tex, uint32_t kind, Tex11** out) {
    D3D11_TEXTURE2D_DESC desc;
    HRESULT hr = S_OK;
    *out = NULL;
    Tex11* t = wm_alloc(sizeof *t);
    if (!t) {
        ID3D11Texture2D_Release(tex);
        return E_OUTOFMEMORY;
    }
    t->owners = 1;
    t->dev = wm11_retain(d);
    t->tex = tex;
    ID3D11Texture2D_GetDesc(tex, &desc);
    t->width = desc.Width;
    t->height = desc.Height;
    t->format = desc.Format;
    if (kind == WM11_SHARED && (desc.MiscFlags & D3D11_RESOURCE_MISC_SHARED_KEYEDMUTEX)) kind = WM11_KEYED;
    t->kind = kind;
    ID3D11Resource* r = (ID3D11Resource*)tex;
    if (desc.BindFlags & D3D11_BIND_RENDER_TARGET) {
        if (desc.Format == DXGI_FORMAT_NV12) {
            D3D11_RENDER_TARGET_VIEW_DESC view = {.Format = DXGI_FORMAT_R8_UNORM,
                                                  .ViewDimension = D3D11_RTV_DIMENSION_TEXTURE2D};
            hr = ID3D11Device_CreateRenderTargetView(d->dev, r, &view, &t->plane[0]);
            view.Format = DXGI_FORMAT_R8G8_UNORM;
            if (SUCCEEDED(hr)) hr = ID3D11Device_CreateRenderTargetView(d->dev, r, &view, &t->plane[1]);
        } else {
            hr = ID3D11Device_CreateRenderTargetView(d->dev, r, NULL, &t->plane[0]);
        }
    }
    if (SUCCEEDED(hr) && (desc.BindFlags & D3D11_BIND_SHADER_RESOURCE) && desc.Format != DXGI_FORMAT_NV12)
        hr = ID3D11Device_CreateShaderResourceView(d->dev, r, NULL, &t->seen);
    if (SUCCEEDED(hr) && kind == WM11_KEYED)
        hr = ID3D11Texture2D_QueryInterface(tex, &IID_IDXGIKeyedMutex, (void**)&t->mutex);
    if (FAILED(hr)) {
        wm11_texture_drop(t);
        return hr;
    }
    *out = t;
    return S_OK;
}

int32_t wm11_texture_new(Dev11* d, uint32_t width, uint32_t height, uint32_t format, uint32_t kind, uint32_t encoder,
                         Tex11** out) {
    D3D11_TEXTURE2D_DESC desc = {.Width = width,
                                 .Height = height,
                                 .MipLevels = 1,
                                 .ArraySize = 1,
                                 .Format = (DXGI_FORMAT)format,
                                 .SampleDesc = {1, 0},
                                 .Usage = D3D11_USAGE_DEFAULT,
                                 .BindFlags = D3D11_BIND_RENDER_TARGET | D3D11_BIND_SHADER_RESOURCE};
    ID3D11Texture2D* tex = NULL;
    *out = NULL;
    /* What every GPU of this level has. Some take more, and then no encoder does. */
    if (width > D3D11_REQ_TEXTURE2D_U_OR_V_DIMENSION || height > D3D11_REQ_TEXTURE2D_U_OR_V_DIMENSION) return E_INVALIDARG;
    /* NV12 has half as many of each colour in both directions, so an odd size has no meaning. */
    if (format == DXGI_FORMAT_NV12 && ((width | height) & 1)) return E_INVALIDARG;
    if (encoder) desc.BindFlags |= D3D11_BIND_VIDEO_ENCODER;
    if (kind == WM11_READ) {
        desc.Usage = D3D11_USAGE_STAGING;
        desc.BindFlags = 0;
        desc.CPUAccessFlags = D3D11_CPU_ACCESS_READ;
    }
    if (kind == WM11_KEYED) desc.MiscFlags = D3D11_RESOURCE_MISC_SHARED_KEYEDMUTEX | D3D11_RESOURCE_MISC_SHARED_NTHANDLE;
    if (kind == WM11_SHARED) desc.MiscFlags = D3D11_RESOURCE_MISC_SHARED | D3D11_RESOURCE_MISC_SHARED_NTHANDLE;
    HRESULT hr = ID3D11Device_CreateTexture2D(d->dev, &desc, NULL, &tex);
    return FAILED(hr) ? hr : wm11_adopt(d, tex, kind, out);
}

void wm11_texture_facts(Tex11* t, uint32_t* out) {
    out[0] = t->width;
    out[1] = t->height;
    out[2] = t->format;
    out[3] = t->kind;
}

void* wm11_texture_raw(Tex11* t) { return t->tex; }

int32_t wm11_texture_handle(Tex11* t, uintptr_t* out) {
    IDXGIResource1* r = NULL;
    HANDLE h = NULL;
    *out = 0;
    if (t->kind != WM11_KEYED && t->kind != WM11_SHARED) return DXGI_ERROR_INVALID_CALL;
    HRESULT hr = ID3D11Texture2D_QueryInterface(t->tex, &IID_IDXGIResource1, (void**)&r);
    if (SUCCEEDED(hr))
        hr = IDXGIResource1_CreateSharedHandle(r, NULL, DXGI_SHARED_RESOURCE_READ | DXGI_SHARED_RESOURCE_WRITE, NULL, &h);
    WM_RELEASE(r);
    if (SUCCEEDED(hr)) wm_count(WM_HANDLES, 1);
    *out = (uintptr_t)h;
    return hr;
}

int32_t wm11_texture_open(Dev11* d, uintptr_t handle, Tex11** out) {
    ID3D11Texture2D* tex = NULL;
    *out = NULL;
    HRESULT hr = ID3D11Device1_OpenSharedResource1(d->dev1, (HANDLE)handle, &IID_ID3D11Texture2D, (void**)&tex);
    return FAILED(hr) ? hr : wm11_adopt(d, tex, WM11_SHARED, out);
}

/* Whether the GPU may use the texture now: S_OK, or why not. */
static HRESULT usable(const Tex11* t) {
    return t->mapped || (t->mutex && !t->held) ? DXGI_ERROR_INVALID_CALL : wm11_device_status(t->dev);
}

static HRESULT both_usable(const Tex11* a, const Tex11* b) {
    HRESULT hr = usable(a);
    return SUCCEEDED(hr) ? usable(b) : hr;
}

/* AcquireSync answers a wait that ran out with WAIT_TIMEOUT, and a mutex whose owner died with
 * WAIT_ABANDONED. Both are above zero, so SUCCEEDED says yes to them. */
int32_t wm11_acquire(Tex11* t, uint64_t key, uint32_t ms) {
    if (!t->mutex || t->held) return DXGI_ERROR_INVALID_CALL;
    HRESULT hr = IDXGIKeyedMutex_AcquireSync(t->mutex, key, ms);
    if (hr == WAIT_TIMEOUT) return DXGI_ERROR_WAIT_TIMEOUT;
    if (hr == WAIT_ABANDONED) return HRESULT_FROM_WIN32(ERROR_ABANDONED_WAIT_0);
    if (SUCCEEDED(hr)) {
        t->held = 1;
        t->key = key;
    }
    return hr;
}

int32_t wm11_release(Tex11* t, uint64_t key) {
    if (!t->mutex || !t->held || t->mapped) return DXGI_ERROR_INVALID_CALL;
    HRESULT hr = IDXGIKeyedMutex_ReleaseSync(t->mutex, key);
    if (SUCCEEDED(hr)) t->held = 0;
    return hr;
}

int32_t wm11_copy(Tex11* from, Tex11* into) {
    Dev11* d = from->dev;
    if (into->dev->dev != d->dev || from == into || from->width != into->width || from->height != into->height ||
        from->format != into->format)
        return E_INVALIDARG;
    HRESULT hr = both_usable(from, into);
    if (FAILED(hr)) return hr;
    ID3D11DeviceContext1_CopyResource(d->ctx, (ID3D11Resource*)into->tex, (ID3D11Resource*)from->tex);
    hr = wm11_device_status(d);
    if (SUCCEEDED(hr)) moved(d, into->kind == WM11_READ ? WM11_DOWN : from->kind == WM11_READ ? WM11_UP : WM11_ACROSS);
    return hr;
}

/* Copies the part of `from` that starts at its corner into the corner of `into`, as large as the
 * smaller of the two: a captured surface can be larger than what's in it. Direct3D copies nothing of
 * NV12 for an odd size, and says nothing either. */
int32_t wm11_copy_corner(Tex11* from, Tex11* into, uint32_t width, uint32_t height) {
    Dev11* d = from->dev;
    D3D11_BOX box = {0, 0, 0, width, height, 1};
    if (into->dev->dev != d->dev || from == into || from->format != into->format || !width || !height ||
        width > from->width || height > from->height || width > into->width || height > into->height ||
        (from->format == DXGI_FORMAT_NV12 && (width | height) & 1))
        return E_INVALIDARG;
    HRESULT hr = both_usable(from, into);
    if (FAILED(hr)) return hr;
    ID3D11DeviceContext1_CopySubresourceRegion(d->ctx, (ID3D11Resource*)into->tex, 0, 0, 0, 0, (ID3D11Resource*)from->tex, 0,
                                               &box);
    hr = wm11_device_status(d);
    if (SUCCEEDED(hr)) moved(d, into->kind == WM11_READ ? WM11_DOWN : WM11_ACROSS);
    return hr;
}

/* The bytes of a row in memory, or 0 for a format whose pixels aren't known here. */
static uint32_t row_bytes(const Tex11* t) {
    switch (t->format) {
        case DXGI_FORMAT_R16G16B16A16_FLOAT: return t->width * 8;
        case DXGI_FORMAT_B8G8R8A8_UNORM: return t->width * 4;
        case DXGI_FORMAT_NV12: return t->width;
        default: return 0;
    }
}

/* Pixels from memory, `pitch` bytes to a row. Direct3D isn't told how many bytes there are, and
 * reads a whole row from where each one starts. */
int32_t wm11_write(Tex11* t, const uint8_t* bytes, size_t n, uint32_t pitch) {
    size_t rows = t->format == DXGI_FORMAT_NV12 ? (size_t)t->height * 3 / 2 : t->height;
    uint32_t row = row_bytes(t);
    if (t->kind == WM11_READ || row == 0 || pitch < row || n / pitch < rows) return E_INVALIDARG;
    HRESULT hr = usable(t);
    if (FAILED(hr)) return hr;
    ID3D11DeviceContext1_UpdateSubresource(t->dev->ctx, (ID3D11Resource*)t->tex, 0, NULL, bytes, pitch, 0);
    hr = wm11_device_status(t->dev);
    if (SUCCEEDED(hr)) moved(t->dev, WM11_UP);
    return hr;
}

/* Fills rectangles, four numbers each, with one colour, or the whole texture for none of them. */
int32_t wm11_fill(Tex11* t, uint32_t plane, const float* colour, const int32_t* rects, uint32_t n) {
    if (plane > 1 || !t->plane[plane]) return E_INVALIDARG;
    HRESULT hr = usable(t);
    if (FAILED(hr)) return hr;
    ID3D11DeviceContext1_ClearView(t->dev->ctx, (ID3D11View*)t->plane[plane], colour, n ? (const D3D11_RECT*)rects : NULL, n);
    return wm11_device_status(t->dev);
}

/* Reading. The texture is one of the CPU's, WM11_READ, which a copy filled before. */

int32_t wm11_map(Tex11* t, uint32_t wait) {
    if (t->kind != WM11_READ || t->mapped) return DXGI_ERROR_INVALID_CALL;
    HRESULT hr = wm11_device_status(t->dev);
    if (FAILED(hr)) return hr;
    hr = ID3D11DeviceContext1_Map(t->dev->ctx, (ID3D11Resource*)t->tex, 0, D3D11_MAP_READ,
                                          wait ? 0 : D3D11_MAP_FLAG_DO_NOT_WAIT, &t->at);
    if (SUCCEEDED(hr)) t->mapped = 1;
    return hr;
}

int32_t wm11_unmap(Tex11* t) {
    if (!t->mapped) return DXGI_ERROR_INVALID_CALL;
    ID3D11DeviceContext1_Unmap(t->dev->ctx, (ID3D11Resource*)t->tex, 0);
    t->mapped = 0;
    return S_OK;
}

/* The rows of a mapped texture put together, `row` bytes of each: NV12's luma, then its chroma. */
int32_t wm11_rows(Tex11* t, uint32_t row, uint8_t* out, size_t n) {
    size_t rows = t->format == DXGI_FORMAT_NV12 ? (size_t)t->height * 3 / 2 : t->height;
    if (!t->mapped) return DXGI_ERROR_INVALID_CALL;
    if (row > t->at.RowPitch || n != rows * row) return E_INVALIDARG;
    for (size_t y = 0; y < rows; y++) CopyMemory(out + y * row, (const uint8_t*)t->at.pData + y * t->at.RowPitch, row);
    return S_OK;
}

/* The passes. */

static HRESULT make_passes(Dev11* d) {
    ID3D11Device* dev = d->dev;
    HRESULT hr = S_OK;
    if (d->mixing) return S_OK;
    D3D11_BUFFER_DESC buffer = {
        .ByteWidth = 80, .Usage = D3D11_USAGE_DEFAULT, .BindFlags = D3D11_BIND_CONSTANT_BUFFER};
    D3D11_SAMPLER_DESC sampler = {.Filter = D3D11_FILTER_MIN_MAG_LINEAR_MIP_POINT,
                                  .AddressU = D3D11_TEXTURE_ADDRESS_CLAMP,
                                  .AddressV = D3D11_TEXTURE_ADDRESS_CLAMP,
                                  .AddressW = D3D11_TEXTURE_ADDRESS_CLAMP,
                                  .ComparisonFunc = D3D11_COMPARISON_NEVER};
    if (!d->corner) hr = ID3D11Device_CreateVertexShader(dev, shader_corner, sizeof shader_corner, NULL, &d->corner);
    if (SUCCEEDED(hr) && !d->compose)
        hr = ID3D11Device_CreatePixelShader(dev, shader_compose, sizeof shader_compose, NULL, &d->compose);
    if (SUCCEEDED(hr) && !d->luma)
        hr = ID3D11Device_CreatePixelShader(dev, shader_luma, sizeof shader_luma, NULL, &d->luma);
    if (SUCCEEDED(hr) && !d->chroma)
        hr = ID3D11Device_CreatePixelShader(dev, shader_chroma, sizeof shader_chroma, NULL, &d->chroma);
    if (SUCCEEDED(hr) && !d->look) hr = ID3D11Device_CreateBuffer(dev, &buffer, NULL, &d->look);
    buffer.ByteWidth = 48;
    if (SUCCEEDED(hr) && !d->matrix) hr = ID3D11Device_CreateBuffer(dev, &buffer, NULL, &d->matrix);
    if (SUCCEEDED(hr)) hr = ID3D11Device_CreateSamplerState(dev, &sampler, &d->mixing);
    return hr;
}

/* One pass over `into`, or over the rectangle `at` of it. The context is left with nothing bound, so
 * no texture is kept alive or can't be written because an old pass still reads it. */
static void draw(Dev11* d, ID3D11PixelShader* shader, ID3D11RenderTargetView* into, uint32_t width, uint32_t height,
                 const int32_t* at, ID3D11ShaderResourceView* source, ID3D11ShaderResourceView* over) {
    ID3D11DeviceContext1* c = d->ctx;
    D3D11_VIEWPORT view = {0, 0, (float)width, (float)height, 0, 1};
    ID3D11ShaderResourceView* seen[2] = {source, over};
    ID3D11Buffer* constants[2] = {d->look, d->matrix};
    if (at) {
        view.TopLeftX = (float)at[0];
        view.TopLeftY = (float)at[1];
        view.Width = (float)(at[2] - at[0]);
        view.Height = (float)(at[3] - at[1]);
    }
    ID3D11DeviceContext1_ClearState(c);
    ID3D11DeviceContext1_IASetPrimitiveTopology(c, D3D11_PRIMITIVE_TOPOLOGY_TRIANGLELIST);
    ID3D11DeviceContext1_VSSetShader(c, d->corner, NULL, 0);
    ID3D11DeviceContext1_PSSetShader(c, shader, NULL, 0);
    ID3D11DeviceContext1_PSSetConstantBuffers(c, 0, 2, constants);
    ID3D11DeviceContext1_PSSetSamplers(c, 0, 1, &d->mixing);
    ID3D11DeviceContext1_RSSetViewports(c, 1, &view);
    ID3D11DeviceContext1_OMSetRenderTargets(c, 1, &into, NULL);
    ID3D11DeviceContext1_PSSetShaderResources(c, 0, 2, seen);
    ID3D11DeviceContext1_Draw(c, 3, 0);
    ID3D11DeviceContext1_ClearState(c);
}

/* `look` is the shader's constants, and `at` the rectangle the picture fills, outside which the
 * output is black. */
int32_t wm11_compose(Tex11* from, Tex11* cursor, Tex11* into, const void* look, const int32_t* at) {
    static const float black[4] = {0, 0, 0, 1};
    Dev11* d = from->dev;
    if (into->dev->dev != d->dev || (cursor && cursor->dev->dev != d->dev) || from == into || !from->seen ||
        (cursor && !cursor->seen) || !into->plane[0] || into->plane[1])
        return E_INVALIDARG;
    HRESULT hr = both_usable(from, into);
    if (SUCCEEDED(hr) && cursor) hr = usable(cursor);
    if (FAILED(hr)) return hr;
    ID3D11Multithread_Enter(d->lock);
    hr = make_passes(d);
    if (SUCCEEDED(hr)) {
        if (at[0] > 0 || at[1] > 0 || at[2] < (int32_t)into->width || at[3] < (int32_t)into->height)
            ID3D11DeviceContext1_ClearRenderTargetView(d->ctx, into->plane[0], black);
        ID3D11DeviceContext1_UpdateSubresource(d->ctx, (ID3D11Resource*)d->look, 0, NULL, look, 0, 0);
        draw(d, d->compose, into->plane[0], 0, 0, at, from->seen, cursor ? cursor->seen : NULL);
        hr = wm11_device_status(d);
    }
    ID3D11Multithread_Leave(d->lock);
    if (SUCCEEDED(hr)) moved(d, WM11_DRAWN);
    return hr;
}

int32_t wm11_to_nv12(Tex11* from, Tex11* into, const float* matrix) {
    Dev11* d = from->dev;
    if (into->dev->dev != d->dev || !from->seen || into->format != DXGI_FORMAT_NV12 || !into->plane[1] ||
        from->width != into->width || from->height != into->height)
        return E_INVALIDARG;
    HRESULT hr = both_usable(from, into);
    if (FAILED(hr)) return hr;
    ID3D11Multithread_Enter(d->lock);
    hr = make_passes(d);
    if (SUCCEEDED(hr)) {
        ID3D11DeviceContext1_UpdateSubresource(d->ctx, (ID3D11Resource*)d->matrix, 0, NULL, matrix, 0, 0);
        draw(d, d->luma, into->plane[0], into->width, into->height, NULL, from->seen, NULL);
        draw(d, d->chroma, into->plane[1], into->width / 2, into->height / 2, NULL, from->seen, NULL);
        hr = wm11_device_status(d);
    }
    ID3D11Multithread_Leave(d->lock);
    if (SUCCEEDED(hr)) moved(d, WM11_DRAWN);
    return hr;
}

/* Fences. */

typedef struct Fence11 {
    Dev11* dev;
    ID3D11Fence* fence;
} Fence11;

int32_t wm11_fence_drop(Fence11* f) {
    WM_RELEASE(f->fence);
    wm11_device_drop(f->dev);
    wm_free(f);
    return S_OK;
}

static int32_t fence_of(Dev11* d, HRESULT hr, ID3D11Fence* fence, Fence11** out) {
    *out = NULL;
    if (FAILED(hr)) return hr;
    Fence11* f = wm_alloc(sizeof *f);
    if (!f) {
        ID3D11Fence_Release(fence);
        return E_OUTOFMEMORY;
    }
    f->dev = wm11_retain(d);
    f->fence = fence;
    *out = f;
    return S_OK;
}

int32_t wm11_fence_new(Dev11* d, uint64_t from, Fence11** out) {
    ID3D11Fence* fence = NULL;
    *out = NULL;
    if (!d->dev5 || !d->ctx4) return DXGI_ERROR_UNSUPPORTED;
    HRESULT hr = ID3D11Device5_CreateFence(d->dev5, from, D3D11_FENCE_FLAG_SHARED, &IID_ID3D11Fence, (void**)&fence);
    return fence_of(d, hr, fence, out);
}

int32_t wm11_fence_open(Dev11* d, uintptr_t handle, Fence11** out) {
    ID3D11Fence* fence = NULL;
    *out = NULL;
    if (!d->dev5 || !d->ctx4) return DXGI_ERROR_UNSUPPORTED;
    HRESULT hr = ID3D11Device5_OpenSharedFence(d->dev5, (HANDLE)handle, &IID_ID3D11Fence, (void**)&fence);
    return fence_of(d, hr, fence, out);
}

int32_t wm11_fence_handle(Fence11* f, uintptr_t* out) {
    HANDLE h = NULL;
    HRESULT hr = ID3D11Fence_CreateSharedHandle(f->fence, NULL, GENERIC_ALL, NULL, &h);
    if (SUCCEEDED(hr)) wm_count(WM_HANDLES, 1);
    *out = (uintptr_t)h;
    return hr;
}

uint64_t wm11_fence_done(Fence11* f) { return ID3D11Fence_GetCompletedValue(f->fence); }

/* Whether the fence's device is still there, and the one that made it, which may be another's. */
int32_t wm11_fence_status(Fence11* f) {
    HRESULT hr = wm11_device_status(f->dev);
    return SUCCEEDED(hr) && wm11_fence_done(f) == UINT64_MAX ? DXGI_ERROR_DEVICE_REMOVED : hr;
}

/* Has the GPU set the fence to `value` once it's done with everything before this. */
int32_t wm11_signal(Fence11* f, uint64_t value) {
    HRESULT hr = wm11_fence_status(f);
    if (FAILED(hr)) return hr;
    hr = ID3D11DeviceContext4_Signal(f->dev->ctx4, f->fence, value);
    /* The signal is queued with the rest, and would wait there for more. */
    if (SUCCEEDED(hr)) ID3D11DeviceContext1_Flush(f->dev->ctx);
    return FAILED(hr) ? hr : wm11_device_status(f->dev);
}

/* Has the GPU do nothing after this until the fence is at `value`. */
int32_t wm11_wait(Fence11* f, uint64_t value) {
    HRESULT hr = wm11_device_status(f->dev);
    if (FAILED(hr)) return hr;
    hr = ID3D11DeviceContext4_Wait(f->dev->ctx4, f->fence, value);
    return FAILED(hr) ? hr : wm11_device_status(f->dev);
}

/* Sets the event once the fence is at `value`. */
int32_t wm11_fence_event(Fence11* f, uint64_t value, uintptr_t event) {
    return ID3D11Fence_SetEventOnCompletion(f->fence, value, (HANDLE)event);
}
