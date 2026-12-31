/* Windows Graphics Capture and Desktop Duplication, up to the surface of a frame. screen.calx wraps
 * it, and capture.calx decides what's done about what they say.
 *
 * Both hold a frame until it's given back, and give no other meanwhile. Neither calls Calx: Windows
 * says on threads of its own that a frame came, and all that's done there is to set an event. */
#include "screen.h"
#include "narrow.h"
#include <dwmapi.h>
#include <dxgi1_6.h>
#include <windows.foundation.metadata.h>

/* RO_E_CLOSED, which stands for a target that's gone for good. */
#define CLOSED ((HRESULT)0x80000013L)

typedef __x_ABI_CWindows_CFoundation_CIClosable Closable;
#define FRAME_ARRIVED __FITypedEventHandler_2_Windows__CGraphics__CCapture__CDirect3D11CaptureFramePool_IInspectable
#define ITEM_CLOSED __FITypedEventHandler_2_Windows__CGraphics__CCapture__CGraphicsCaptureItem_IInspectable

static const ScreenSystem windows = {
    .displays = CreateDXGIFactory1,
    .factory = RoGetActivationFactory,
    .config_sizes = GetDisplayConfigBufferSizes,
    .config = QueryDisplayConfig,
    .config_info = DisplayConfigGetDeviceInfo,
    .is_window = IsWindow,
    .monitor_of = MonitorFromWindow,
    .affinity = GetWindowDisplayAffinity,
};
const ScreenSystem* wmc_system = &windows;

/* Displays. */

static int64_t luid_number(LUID l) { return ((int64_t)l.HighPart << 32) | l.LowPart; }

/* A program that doesn't say it knows of displays with different scales is told sizes and places that
 * aren't theirs, and gets no frames in HDR. So this thread says so while it asks. */
static DPI_AWARENESS_CONTEXT see(DPI_AWARENESS_CONTEXT as) {
    typedef DPI_AWARENESS_CONTEXT(WINAPI * Set)(DPI_AWARENESS_CONTEXT);
    Set set = (Set)(void*)GetProcAddress(GetModuleHandleW(L"user32.dll"), "SetThreadDpiAwarenessContext");
    return set && as ? set(as) : NULL;
}

/* How many nits SDR's white has on the display Windows calls `name`. */
static float white_of(const wchar_t* name) {
    UINT32 paths = 0, modes = 0;
    DISPLAYCONFIG_PATH_INFO* path = NULL;
    DISPLAYCONFIG_MODE_INFO* mode = NULL;
    float white = 80.0f;
    if (wmc_system->config_sizes(QDC_ONLY_ACTIVE_PATHS, &paths, &modes)) return white;
    path = wm_alloc(paths * sizeof *path);
    mode = wm_alloc(modes * sizeof *mode);
    if (path && mode && !wmc_system->config(QDC_ONLY_ACTIVE_PATHS, &paths, path, &modes, mode, NULL)) {
        for (UINT32 i = 0; i < paths; i++) {
            DISPLAYCONFIG_SOURCE_DEVICE_NAME source = {
                .header = {DISPLAYCONFIG_DEVICE_INFO_GET_SOURCE_NAME, sizeof source, path[i].sourceInfo.adapterId,
                           path[i].sourceInfo.id}};
            DISPLAYCONFIG_SDR_WHITE_LEVEL level = {
                .header = {DISPLAYCONFIG_DEVICE_INFO_GET_SDR_WHITE_LEVEL, sizeof level, path[i].targetInfo.adapterId,
                           path[i].targetInfo.id}};
            if (wmc_system->config_info(&source.header) || wcscmp(source.viewGdiDeviceName, name)) continue;
            /* In thousandths of 80 nits. */
            if (!wmc_system->config_info(&level.header) && level.SDRWhiteLevel)
                white = (float)level.SDRWhiteLevel * 0.08f;
            break;
        }
    }
    wm_free(path);
    wm_free(mode);
    return white;
}

static HRESULT describe(IDXGIAdapter1* adapter, IDXGIOutput* output, Display* out) {
    DXGI_ADAPTER_DESC1 on;
    DXGI_OUTPUT_DESC desc;
    IDXGIOutput6* six = NULL;
    HRESULT hr = IDXGIAdapter1_GetDesc1(adapter, &on);
    if (SUCCEEDED(hr)) hr = IDXGIOutput_GetDesc(output, &desc);
    if (FAILED(hr)) return hr;
    ZeroMemory(out, sizeof *out);
    out->output = (uint64_t)(uintptr_t)desc.Monitor;
    out->adapter = luid_number(on.AdapterLuid);
    out->left = desc.DesktopCoordinates.left;
    out->top = desc.DesktopCoordinates.top;
    out->width = (uint32_t)(desc.DesktopCoordinates.right - desc.DesktopCoordinates.left);
    out->height = (uint32_t)(desc.DesktopCoordinates.bottom - desc.DesktopCoordinates.top);
    out->rotation = desc.Rotation > DXGI_MODE_ROTATION_IDENTITY ? (uint32_t)desc.Rotation - 1 : 0;
    out->white = 80.0f;
    if (SUCCEEDED(IDXGIOutput_QueryInterface(output, &IID_IDXGIOutput6, (void**)&six))) {
        DXGI_OUTPUT_DESC1 more;
        if (SUCCEEDED(IDXGIOutput6_GetDesc1(six, &more)) && more.ColorSpace == DXGI_COLOR_SPACE_RGB_FULL_G2084_NONE_P2020) {
            out->hdr = 1;
            out->white = white_of(desc.DeviceName);
        }
        WM_RELEASE(six);
    }
    return S_OK;
}

/* The display at `at`, or the one that's `monitor` if that isn't 0, with its output for whoever
 * wants it. DXGI_ERROR_NOT_FOUND past the last, and for one that's gone. */
static HRESULT find_display(uint32_t at, uint64_t monitor, Display* out, IDXGIOutput** output) {
    IDXGIFactory1* factory = NULL;
    HRESULT hr = wmc_system->displays(&IID_IDXGIFactory1, (void**)&factory);
    DPI_AWARENESS_CONTEXT before = see(DPI_AWARENESS_CONTEXT_PER_MONITOR_AWARE_V2);
    int found = 0;
    for (UINT i = 0; SUCCEEDED(hr) && !found; i++) {
        IDXGIAdapter1* adapter = NULL;
        hr = IDXGIFactory1_EnumAdapters1(factory, i, &adapter);
        for (UINT j = 0; SUCCEEDED(hr) && !found; j++) {
            IDXGIOutput* one = NULL;
            if (FAILED(IDXGIAdapter1_EnumOutputs(adapter, j, &one))) break;
            Display d;
            if (SUCCEEDED(describe(adapter, one, &d)) && d.output && (monitor ? d.output == monitor : at-- == 0)) {
                *out = d;
                found = 1;
                if (output) {
                    *output = one;
                    one = NULL;
                }
            }
            WM_RELEASE(one);
        }
        WM_RELEASE(adapter);
    }
    see(before);
    WM_RELEASE(factory);
    return found ? S_OK : FAILED(hr) ? hr : DXGI_ERROR_NOT_FOUND;
}

int32_t wmc_display(uint32_t at, Display* out) { return find_display(at, 0, out, NULL); }

/* The display `window` is on, or most of it. */
int32_t wmc_window_display(uint64_t window, Display* out) {
    HWND h = (HWND)(uintptr_t)window;
    if (!wmc_system->is_window(h)) return CLOSED;
    HMONITOR on = wmc_system->monitor_of(h, MONITOR_DEFAULTTONEAREST);
    HRESULT hr = on ? find_display(0, (uint64_t)(uintptr_t)on, out, NULL) : DXGI_ERROR_NOT_FOUND;
    /* While displays come and go there may be none for a moment, and the window is still there. */
    return hr == DXGI_ERROR_NOT_FOUND ? HRESULT_FROM_WIN32(ERROR_DEVICE_NOT_AVAILABLE) : hr;
}

/* What this Windows can do. */

/* Whether a class of WinRT's has a property, or for none whether there's such a class. */
static int has_property(const wchar_t* type, const wchar_t* property) {
    static const wchar_t api[] = L"Windows.Foundation.Metadata.ApiInformation";
    __x_ABI_CWindows_CFoundation_CMetadata_CIApiInformationStatics* info = NULL;
    HSTRING_HEADER a, b, c;
    HSTRING name, t, p;
    boolean yes = 0;
    HRESULT hr = WindowsCreateStringReference(api, (UINT32)wcslen(api), &a, &name);
    if (SUCCEEDED(hr)) hr = WindowsCreateStringReference(type, (UINT32)wcslen(type), &b, &t);
    if (SUCCEEDED(hr)) hr = WindowsCreateStringReference(property, (UINT32)wcslen(property), &c, &p);
    if (SUCCEEDED(hr))
        hr = wmc_system->factory(name, &IID___x_ABI_CWindows_CFoundation_CMetadata_CIApiInformationStatics, (void**)&info);
    if (SUCCEEDED(hr)) hr = info->lpVtbl->IsPropertyPresent(info, t, p, &yes);
    WM_RELEASE(info);
    return SUCCEEDED(hr) && yes;
}

static HRESULT factory_of(const wchar_t* type, REFIID iid, void** out) {
    HSTRING_HEADER header;
    HSTRING name;
    HRESULT hr = WindowsCreateStringReference(type, (UINT32)wcslen(type), &header, &name);
    return SUCCEEDED(hr) ? wmc_system->factory(name, iid, out) : hr;
}

#define ITEM L"Windows.Graphics.Capture.GraphicsCaptureItem"
#define POOL L"Windows.Graphics.Capture.Direct3D11CaptureFramePool"
#define SESSION L"Windows.Graphics.Capture.GraphicsCaptureSession"

/* Keeps COM going in this process without tying it to a thread: a source is opened and polled on
 * whatever thread its capture is on. */
static HRESULT com_on(CO_MTA_USAGE_COOKIE* cookie) {
    HRESULT hr = CoIncrementMTAUsage(cookie);
    if (SUCCEEDED(hr)) wm_count(WM_APARTMENTS, 1);
    return hr;
}

static void com_off(CO_MTA_USAGE_COOKIE* cookie) {
    if (!*cookie) return;
    CoDecrementMTAUsage(*cookie);
    *cookie = NULL;
    wm_count(WM_APARTMENTS, -1);
}

/* Asks without starting anything: 1 for Windows Graphics Capture, 2 for one that can leave the cursor
 * out, 4 for Desktop Duplication, and 8 for one that gives HDR. */
int32_t wmc_support(uint32_t* out) {
    __x_ABI_CWindows_CGraphics_CCapture_CIGraphicsCaptureSessionStatics* statics = NULL;
    CO_MTA_USAGE_COOKIE com = NULL;
    IDXGIOutput* output = NULL;
    IUnknown* can = NULL;
    Display d;
    boolean yes = 0;
    *out = 0;
    HRESULT hr = com_on(&com);
    if (FAILED(hr)) return hr;
    if (SUCCEEDED(factory_of(SESSION, &IID___x_ABI_CWindows_CGraphics_CCapture_CIGraphicsCaptureSessionStatics,
                             (void**)&statics)) &&
        SUCCEEDED(statics->lpVtbl->IsSupported(statics, &yes)) && yes) {
        *out |= 1;
        if (has_property(SESSION, L"IsCursorCaptureEnabled")) *out |= 2;
    }
    WM_RELEASE(statics);
    com_off(&com);
    if (SUCCEEDED(find_display(0, 0, &d, &output))) {
        if (SUCCEEDED(IDXGIOutput_QueryInterface(output, &IID_IDXGIOutput1, (void**)&can))) *out |= 4;
        WM_RELEASE(can);
        if (SUCCEEDED(IDXGIOutput_QueryInterface(output, &IID_IDXGIOutput5, (void**)&can))) *out |= 8;
        WM_RELEASE(can);
        WM_RELEASE(output);
    }
    return S_OK;
}

/* Handlers. Windows calls one from its own threads, and may once more while it's being taken off, so
 * it owns what it touches: the event is its own handle to it. */

typedef struct Bell {
    const struct BellVtbl* vtbl;
    volatile LONG refs, rung;
    HANDLE event;
    const IID* iid;
} Bell;

struct BellVtbl {
    HRESULT(STDMETHODCALLTYPE* QueryInterface)(Bell*, REFIID, void**);
    ULONG(STDMETHODCALLTYPE* AddRef)(Bell*);
    ULONG(STDMETHODCALLTYPE* Release)(Bell*);
    HRESULT(STDMETHODCALLTYPE* Invoke)(Bell*, void*, IInspectable*);
};

static ULONG STDMETHODCALLTYPE bell_add(Bell* b) { return (ULONG)InterlockedIncrement(&b->refs); }

static ULONG STDMETHODCALLTYPE bell_release(Bell* b) {
    LONG left = InterlockedDecrement(&b->refs);
    if (!left) {
        CloseHandle(b->event);
        wm_free(b);
        wm_count(WM_HANDLES, -1);
    }
    return (ULONG)left;
}

static HRESULT STDMETHODCALLTYPE bell_query(Bell* b, REFIID iid, void** out) {
    /* That it can be called from any thread, as it is. */
    static const GUID agile = {0x94ea2b94, 0xe9cc, 0x49e0, {0xc0, 0xff, 0xee, 0x64, 0xca, 0x8f, 0x5b, 0x90}};
    *out = NULL;
    if (!IsEqualIID(iid, &IID_IUnknown) && !IsEqualIID(iid, &agile) && !IsEqualIID(iid, b->iid)) return E_NOINTERFACE;
    bell_add(b);
    *out = b;
    return S_OK;
}

static HRESULT STDMETHODCALLTYPE bell_ring(Bell* b, void* sender, IInspectable* args) {
    (void)sender;
    (void)args;
    InterlockedExchange(&b->rung, 1);
    SetEvent(b->event);
    return S_OK;
}

static const struct BellVtbl bell_vtbl = {bell_query, bell_add, bell_release, bell_ring};

static HRESULT bell_new(HANDLE event, const IID* iid, Bell** out) {
    Bell* b = wm_alloc(sizeof *b);
    if (!b) return E_OUTOFMEMORY;
    if (!DuplicateHandle(GetCurrentProcess(), event, GetCurrentProcess(), &b->event, 0, FALSE, DUPLICATE_SAME_ACCESS)) {
        HRESULT hr = wm_last();
        wm_free(b);
        return hr;
    }
    b->vtbl = &bell_vtbl;
    b->refs = 1;
    b->iid = iid;
    wm_count(WM_HANDLES, 1);
    *out = b;
    return S_OK;
}

/* Windows Graphics Capture. */

struct Wgc {
    uint32_t of_window; /* and not of a display */
    HWND window;
    HMONITOR monitor;
    CO_MTA_USAGE_COOKIE com;
    CaptureItem* item;
    HANDLE event;
    /* While it's open: */
    Dev11* dev;
    IDXGIFactory1* displays; /* which stops being current when a display changes */
    CaptureDevice* device;
    CapturePool* pool;
    CaptureSession* session;
    Bell *arrived, *closed;
    EventRegistrationToken arrived_at, closed_at;
    int hears_arrived, hears_closed;
    CaptureFrame* frame; /* the one that's held */
    uint32_t hdr;
};

int32_t wmc_graphics_new(uint64_t target, uint32_t of_window, Wgc** out) {
    *out = NULL;
    Wgc* w = wm_alloc(sizeof *w);
    if (!w) return E_OUTOFMEMORY;
    w->of_window = of_window;
    if (of_window) w->window = (HWND)(uintptr_t)target;
    else w->monitor = (HMONITOR)(uintptr_t)target;
    w->event = CreateEventW(NULL, FALSE, FALSE, NULL);
    if (!w->event) {
        HRESULT hr = wm_last();
        wm_free(w);
        return hr;
    }
    wm_count(WM_HANDLES, 1);
    *out = w;
    return S_OK;
}

/* Whether there's a target to ask for. Without a window or a display, Windows could take the request
 * for all displays at once, so it's never asked. */
static HRESULT is_there(Wgc* w) {
    if (w->of_window) return wmc_system->is_window(w->window) ? S_OK : CLOSED;
    return w->monitor ? S_OK : DXGI_ERROR_NOT_FOUND;
}

static HRESULT make_item(Wgc* w) {
    NItemInterop* interop = NULL;
    const IID* iid = &IID___x_ABI_CWindows_CGraphics_CCapture_CIGraphicsCaptureItem;
    if (w->item) return S_OK;
    HRESULT hr = is_there(w);
    if (SUCCEEDED(hr) && !w->com) hr = com_on(&w->com);
    if (SUCCEEDED(hr)) hr = factory_of(ITEM, &NIID_ItemInterop, (void**)&interop);
    if (SUCCEEDED(hr))
        hr = w->window ? interop->lpVtbl->CreateForWindow(interop, w->window, iid, (void**)&w->item)
                       : interop->lpVtbl->CreateForMonitor(interop, w->monitor, iid, (void**)&w->item);
    WM_RELEASE(interop);
    return hr;
}

/* The target, whose size is that of the frames: a window's without its shadow. */
int32_t wmc_graphics_target(Wgc* w, Display* out) {
    __x_ABI_CWindows_CGraphics_CSizeInt32 size = {0, 0};
    HRESULT hr = is_there(w);
    if (SUCCEEDED(hr))
        hr = w->window ? wmc_window_display((uint64_t)(uintptr_t)w->window, out)
                       : find_display(0, (uint64_t)(uintptr_t)w->monitor, out, NULL);
    if (SUCCEEDED(hr) && !out->output) hr = DXGI_ERROR_NOT_FOUND;
    if (SUCCEEDED(hr)) hr = make_item(w);
    if (SUCCEEDED(hr)) hr = w->item->lpVtbl->get_Size(w->item, &size);
    if (FAILED(hr)) return hr;
    out->width = size.Width > 0 ? (uint32_t)size.Width : 0;
    out->height = size.Height > 0 ? (uint32_t)size.Height : 0;
    /* The system turns the picture itself. */
    out->rotation = 0;
    return S_OK;
}

/* What's released isn't given back until it's closed, for these. */
static void close_it(IUnknown* it) {
    Closable* c = NULL;
    if (it && SUCCEEDED(IUnknown_QueryInterface(it, &IID___x_ABI_CWindows_CFoundation_CIClosable, (void**)&c))) {
        c->lpVtbl->Close(c);
        WM_RELEASE(c);
    }
}

int32_t wmc_graphics_give_back(Wgc* w) {
    if (!w->frame) return DXGI_ERROR_INVALID_CALL;
    close_it((IUnknown*)w->frame);
    WM_RELEASE(w->frame);
    return S_OK;
}

int32_t wmc_graphics_close(Wgc* w) {
    if (w->frame) wmc_graphics_give_back(w);
    if (w->hears_arrived) w->pool->lpVtbl->remove_FrameArrived(w->pool, w->arrived_at);
    if (w->hears_closed) w->item->lpVtbl->remove_Closed(w->item, w->closed_at);
    w->hears_arrived = w->hears_closed = 0;
    close_it((IUnknown*)w->session);
    close_it((IUnknown*)w->pool);
    WM_RELEASE(w->session);
    WM_RELEASE(w->pool);
    WM_RELEASE(w->device);
    WM_RELEASE(w->displays);
    WM_RELEASE(w->arrived);
    WM_RELEASE(w->closed);
    /* An item belongs to its target as it was. */
    WM_RELEASE(w->item);
    if (w->dev) wm11_device_drop(w->dev);
    w->dev = NULL;
    return S_OK;
}

int32_t wmc_graphics_drop(Wgc* w) {
    wmc_graphics_close(w);
    com_off(&w->com);
    CloseHandle(w->event);
    wm_count(WM_HANDLES, -1);
    wm_free(w);
    return S_OK;
}

int32_t wmc_graphics_adopt(Wgc* w, Dev11* d, CaptureItem* item, CapturePool* pool, CaptureSession* session) {
    if (w->item != item) {
        WM_RELEASE(w->item);
        w->item = item;
    }
    w->dev = wm11_retain(d);
    w->pool = pool;
    w->session = session;
    HRESULT hr = bell_new(w->event, &IID___FITypedEventHandler_2_Windows__CGraphics__CCapture__CDirect3D11CaptureFramePool_IInspectable,
                          &w->arrived);
    if (SUCCEEDED(hr))
        hr = bell_new(w->event, &IID___FITypedEventHandler_2_Windows__CGraphics__CCapture__CGraphicsCaptureItem_IInspectable,
                      &w->closed);
    if (SUCCEEDED(hr)) hr = pool->lpVtbl->add_FrameArrived(pool, (FRAME_ARRIVED*)w->arrived, &w->arrived_at);
    if (SUCCEEDED(hr)) {
        w->hears_arrived = 1;
        hr = item->lpVtbl->add_Closed(item, (ITEM_CLOSED*)w->closed, &w->closed_at);
    }
    if (SUCCEEDED(hr)) w->hears_closed = 1;
    if (FAILED(hr)) wmc_graphics_close(w);
    return hr;
}

/* In d3d11.dll, and declared for C++ alone in Visual Studio's headers. */
EXTERN_C HRESULT WINAPI CreateDirect3D11DeviceFromDXGIDevice(IDXGIDevice* dxgi, IInspectable** out);

/* WinRT's names for the formats have DXGI's numbers. */
static __x_ABI_CWindows_CGraphics_CDirectX_CDirectXPixelFormat format_for(uint32_t hdr) {
    int format = hdr ? DXGI_FORMAT_R16G16B16A16_FLOAT : DXGI_FORMAT_B8G8R8A8_UNORM;
    return (__x_ABI_CWindows_CGraphics_CDirectX_CDirectXPixelFormat)format;
}

/* A pool can't be made for nothing, which is what a minimized window is as large as. */
static __x_ABI_CWindows_CGraphics_CSizeInt32 at_least_one(uint32_t width, uint32_t height) {
    __x_ABI_CWindows_CGraphics_CSizeInt32 size = {width ? (INT32)width : 1, height ? (INT32)height : 1};
    return size;
}

/* Starts capturing the target, with the cursor or without. */
int32_t wmc_graphics_open(Wgc* w, Dev11* d, uint32_t width, uint32_t height, uint32_t hdr, uint32_t cursor) {
    __x_ABI_CWindows_CGraphics_CCapture_CIDirect3D11CaptureFramePoolStatics2* pools = NULL;
    __x_ABI_CWindows_CGraphics_CCapture_CIGraphicsCaptureSession2* two = NULL;
    CapturePool* pool = NULL;
    CaptureSession* session = NULL;
    CaptureItem* item = NULL;
    CaptureDevice* device = NULL;
    IDXGIDevice* dxgi = NULL;
    IInspectable* it = NULL;
    if (w->pool) return DXGI_ERROR_INVALID_CALL;
    HRESULT hr = make_item(w);
    /* From before the first look at the displays, so none of what changes after it is missed. */
    if (SUCCEEDED(hr)) hr = wmc_system->displays(&IID_IDXGIFactory1, (void**)&w->displays);
    if (SUCCEEDED(hr)) hr = ID3D11Device_QueryInterface(d->dev, &IID_IDXGIDevice, (void**)&dxgi);
    if (SUCCEEDED(hr)) hr = CreateDirect3D11DeviceFromDXGIDevice(dxgi, &it);
    if (SUCCEEDED(hr))
        hr = it->lpVtbl->QueryInterface(it, &IID___x_ABI_CWindows_CGraphics_CDirectX_CDirect3D11_CIDirect3DDevice,
                                        (void**)&device);
    if (SUCCEEDED(hr))
        hr = factory_of(POOL, &IID___x_ABI_CWindows_CGraphics_CCapture_CIDirect3D11CaptureFramePoolStatics2, (void**)&pools);
    if (SUCCEEDED(hr))
        hr = pools->lpVtbl->CreateFreeThreaded(pools, device, format_for(hdr), 2, at_least_one(width, height), &pool);
    if (SUCCEEDED(hr)) hr = pool->lpVtbl->CreateCaptureSession(pool, w->item, &session);
    if (SUCCEEDED(hr)) {
        /* Before Windows 10 2004 the cursor is always there. */
        hr = session->lpVtbl->QueryInterface(session, &IID___x_ABI_CWindows_CGraphics_CCapture_CIGraphicsCaptureSession2,
                                             (void**)&two);
        if (SUCCEEDED(hr))
            hr = two->lpVtbl->put_IsCursorCaptureEnabled(two, cursor != 0);
        else if (cursor)
            hr = S_OK;
    }
    WM_RELEASE(two);
    WM_RELEASE(pools);
    WM_RELEASE(it);
    WM_RELEASE(dxgi);
    w->hdr = hdr;
    w->device = device;
    if (FAILED(hr)) {
        close_it((IUnknown*)session);
        close_it((IUnknown*)pool);
        WM_RELEASE(session);
        WM_RELEASE(pool);
        wmc_graphics_close(w);
        return hr;
    }
    item = w->item;
    hr = wmc_graphics_adopt(w, d, item, pool, session);
    if (SUCCEEDED(hr)) hr = session->lpVtbl->StartCapture(session);
    if (FAILED(hr)) wmc_graphics_close(w);
    return hr;
}

static HRESULT look_at(Wgc* w, FrameFacts* out) {
    __x_ABI_CWindows_CGraphics_CSizeInt32 size = {0, 0};
    __x_ABI_CWindows_CFoundation_CTimeSpan time = {0};
    DWORD affinity = WDA_NONE;
    ZeroMemory(out, sizeof *out);
    HRESULT hr = w->frame->lpVtbl->get_ContentSize(w->frame, &size);
    if (SUCCEEDED(hr)) hr = w->frame->lpVtbl->get_SystemRelativeTime(w->frame, &time);
    if (FAILED(hr)) return hr;
    out->width = size.Width > 0 ? (uint32_t)size.Width : 0;
    out->height = size.Height > 0 ? (uint32_t)size.Height : 0;
    out->time = time.Duration;
    out->changed = 1;
    HMONITOR on = w->window ? wmc_system->monitor_of(w->window, MONITOR_DEFAULTTONEAREST) : w->monitor;
    out->output = (uint64_t)(uintptr_t)on;
    /* A window can ask not to be captured. The system leaves it out, and all there is to do is to say
     * so. */
    if (w->window && wmc_system->affinity(w->window, &affinity)) out->protected_ = affinity != WDA_NONE;
    return S_OK;
}

/* S_OK with a frame, S_FALSE when none came in time, CLOSED for a window that was closed, or
 * DXGI_ERROR_NOT_FOUND for a display that went. */
int32_t wmc_graphics_poll(Wgc* w, uint32_t ms, FrameFacts* out) {
    ULONGLONG until = GetTickCount64() + ms;
    if (!w->pool || w->frame) return DXGI_ERROR_INVALID_CALL;
    for (;;) {
        if (w->closed->rung) return w->window ? CLOSED : DXGI_ERROR_NOT_FOUND;
        if (w->window && !wmc_system->is_window(w->window)) return CLOSED;
        HRESULT hr = wm11_device_status(w->dev);
        if (FAILED(hr)) return hr;
        /* A display was turned, unplugged, or went into HDR: the frames would go on as they were. */
        if (w->displays && !IDXGIFactory1_IsCurrent(w->displays)) return DXGI_ERROR_ACCESS_LOST;
        hr = w->pool->lpVtbl->TryGetNextFrame(w->pool, &w->frame);
        if (FAILED(hr)) return hr;
        if (w->frame) {
            hr = look_at(w, out);
            if (FAILED(hr)) wmc_graphics_give_back(w);
            return hr;
        }
        ULONGLONG now = GetTickCount64();
        if (now >= until) return S_FALSE;
        if (WaitForSingleObject(w->event, (DWORD)(until - now)) == WAIT_FAILED) return wm_last();
    }
}

int32_t wmc_graphics_surface(Wgc* w, Tex11** out) {
    __x_ABI_CWindows_CGraphics_CDirectX_CDirect3D11_CIDirect3DSurface* surface = NULL;
    NDxgiAccess* access = NULL;
    ID3D11Texture2D* tex = NULL;
    *out = NULL;
    if (!w->frame) return DXGI_ERROR_INVALID_CALL;
    HRESULT hr = w->frame->lpVtbl->get_Surface(w->frame, &surface);
    if (SUCCEEDED(hr)) hr = surface->lpVtbl->QueryInterface(surface, &NIID_DxgiAccess, (void**)&access);
    if (SUCCEEDED(hr)) hr = access->lpVtbl->GetInterface(access, &IID_ID3D11Texture2D, (void**)&tex);
    WM_RELEASE(access);
    WM_RELEASE(surface);
    return SUCCEEDED(hr) ? wm11_adopt(w->dev, tex, WM11_GPU, out) : hr;
}

/* The pool's surfaces are as large as it was made. */
int32_t wmc_graphics_resize(Wgc* w, uint32_t width, uint32_t height) {
    if (!w->pool || w->frame) return DXGI_ERROR_INVALID_CALL;
    return w->pool->lpVtbl->Recreate(w->pool, w->device, format_for(w->hdr), 2, at_least_one(width, height));
}

/* Desktop Duplication. */

struct Dup {
    uint64_t monitor;
    Dev11* dev;
    IDXGIOutputDuplication* dup;
    ID3D11Texture2D* tex; /* the frame that's held */
    int32_t x, y;
    uint32_t visible;
    /* The cursor's image, as it was last told, and whether it was asked for since. */
    uint8_t* shape;
    UINT shape_bytes;
    DXGI_OUTDUPL_POINTER_SHAPE_INFO shape_info;
    int fresh;
};

int32_t wmc_dup_new(uint64_t monitor, Dup** out) {
    *out = wm_alloc(sizeof **out);
    if (!*out) return E_OUTOFMEMORY;
    (*out)->monitor = monitor;
    return S_OK;
}

/* The display, whose size is as it's seen. Its surface lies unturned. */
int32_t wmc_dup_target(Dup* x, Display* out) {
    return x->monitor ? find_display(0, x->monitor, out, NULL) : DXGI_ERROR_NOT_FOUND;
}

int32_t wmc_dup_give_back(Dup* x) {
    if (!x->tex) return DXGI_ERROR_INVALID_CALL;
    WM_RELEASE(x->tex);
    return IDXGIOutputDuplication_ReleaseFrame(x->dup);
}

int32_t wmc_dup_close(Dup* x) {
    if (x->tex) wmc_dup_give_back(x);
    WM_RELEASE(x->dup);
    if (x->dev) wm11_device_drop(x->dev);
    x->dev = NULL;
    return S_OK;
}

int32_t wmc_dup_drop(Dup* x) {
    wmc_dup_close(x);
    wm_free(x->shape);
    wm_free(x);
    return S_OK;
}

int32_t wmc_dup_adopt(Dup* x, Dev11* d, IDXGIOutputDuplication* dup) {
    x->dev = wm11_retain(d);
    x->dup = dup;
    x->visible = 0;
    x->fresh = 0;
    return S_OK;
}

int32_t wmc_dup_open(Dup* x, Dev11* d, uint32_t hdr) {
    static const DXGI_FORMAT formats[] = {DXGI_FORMAT_R16G16B16A16_FLOAT, DXGI_FORMAT_B8G8R8A8_UNORM};
    IDXGIOutput* output = NULL;
    IDXGIOutput5* five = NULL;
    IDXGIOutput1* one = NULL;
    IDXGIOutputDuplication* dup = NULL;
    Display now;
    if (x->dup) return DXGI_ERROR_INVALID_CALL;
    HRESULT hr = x->monitor ? find_display(0, x->monitor, &now, &output) : DXGI_ERROR_NOT_FOUND;
    if (FAILED(hr)) return hr;
    DPI_AWARENESS_CONTEXT before = see(DPI_AWARENESS_CONTEXT_PER_MONITOR_AWARE_V2);
    if (SUCCEEDED(IDXGIOutput_QueryInterface(output, &IID_IDXGIOutput5, (void**)&five))) {
        /* An SDR display is asked for BGRA alone, so its frames needn't be made into it. */
        hr = IDXGIOutput5_DuplicateOutput1(five, (IUnknown*)d->dev, 0, hdr ? 2 : 1, hdr ? formats : formats + 1, &dup);
    } else {
        /* Before Windows 10 1703, whose HDR this gives as BGRA. */
        hr = hdr ? DXGI_ERROR_UNSUPPORTED : IDXGIOutput_QueryInterface(output, &IID_IDXGIOutput1, (void**)&one);
        if (SUCCEEDED(hr)) hr = IDXGIOutput1_DuplicateOutput(one, (IUnknown*)d->dev, &dup);
    }
    see(before);
    WM_RELEASE(one);
    WM_RELEASE(five);
    WM_RELEASE(output);
    return SUCCEEDED(hr) ? wmc_dup_adopt(x, d, dup) : hr;
}

static HRESULT read_shape(Dup* x, UINT bytes) {
    UINT need = 0;
    uint8_t* shape = wm_alloc(bytes);
    if (!shape) return E_OUTOFMEMORY;
    HRESULT hr = IDXGIOutputDuplication_GetFramePointerShape(x->dup, bytes, shape, &need, &x->shape_info);
    if (FAILED(hr)) {
        wm_free(shape);
        return hr;
    }
    wm_free(x->shape);
    x->shape = shape;
    x->shape_bytes = bytes;
    x->fresh = 1;
    return S_OK;
}

/* As wmc_graphics_poll. The time is in ticks of the performance counter. */
int32_t wmc_dup_poll(Dup* x, uint32_t ms, FrameFacts* out) {
    DXGI_OUTDUPL_FRAME_INFO info = {0};
    IDXGIResource* res = NULL;
    D3D11_TEXTURE2D_DESC desc;
    if (!x->dup || x->tex) return DXGI_ERROR_INVALID_CALL;
    HRESULT hr = wm11_device_status(x->dev);
    if (FAILED(hr)) return hr;
    hr = IDXGIOutputDuplication_AcquireNextFrame(x->dup, ms, &info, &res);
    if (hr == DXGI_ERROR_WAIT_TIMEOUT) return S_FALSE;
    if (FAILED(hr)) {
        /* A lost device's duplication is lost too. The device is what matters then. */
        HRESULT lost = wm11_device_status(x->dev);
        return FAILED(lost) ? lost : hr;
    }
    hr = IDXGIResource_QueryInterface(res, &IID_ID3D11Texture2D, (void**)&x->tex);
    WM_RELEASE(res);
    if (FAILED(hr)) {
        IDXGIOutputDuplication_ReleaseFrame(x->dup);
        return hr;
    }
    /* Where the pointer is, is told only when it moved. */
    if (info.LastMouseUpdateTime.QuadPart) {
        x->x = info.PointerPosition.Position.x;
        x->y = info.PointerPosition.Position.y;
        x->visible = info.PointerPosition.Visible != 0;
    }
    if (info.PointerShapeBufferSize) hr = read_shape(x, info.PointerShapeBufferSize);
    if (FAILED(hr)) {
        wmc_dup_give_back(x);
        return hr;
    }
    ID3D11Texture2D_GetDesc(x->tex, &desc);
    ZeroMemory(out, sizeof *out);
    out->width = desc.Width;
    out->height = desc.Height;
    out->output = x->monitor;
    out->changed = info.LastPresentTime.QuadPart != 0;
    out->time = out->changed ? info.LastPresentTime.QuadPart : info.LastMouseUpdateTime.QuadPart;
    out->missed = info.AccumulatedFrames > 1 ? info.AccumulatedFrames - 1 : 0;
    out->protected_ = info.ProtectedContentMaskedOut != 0;
    return S_OK;
}

int32_t wmc_dup_surface(Dup* x, Tex11** out) {
    *out = NULL;
    if (!x->tex) return DXGI_ERROR_INVALID_CALL;
    ID3D11Texture2D_AddRef(x->tex);
    return wm11_adopt(x->dev, x->tex, WM11_GPU, out);
}

void wmc_dup_pointer(Dup* x, int32_t* out) {
    out[0] = x->x;
    out[1] = x->y;
    out[2] = (int32_t)x->visible;
}

/* The facts of the cursor's image if it's one that wasn't asked for before: its kind, width, height,
 * pitch and bytes. Gives how many bytes, or 0. */
size_t wmc_dup_shape(Dup* x, uint32_t* out) {
    if (!x->fresh) return 0;
    x->fresh = 0;
    out[0] = x->shape_info.Type;
    out[1] = x->shape_info.Width;
    out[2] = x->shape_info.Height;
    out[3] = x->shape_info.Pitch;
    return x->shape_bytes;
}

void wmc_dup_shape_bytes(Dup* x, uint8_t* out, size_t n) {
    if (n <= x->shape_bytes) memcpy(out, x->shape, n);
}
