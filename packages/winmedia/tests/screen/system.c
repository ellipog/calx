/* Displays and windows of a test's own, behind what c/capture.c asks the system (ScreenSystem in
 * screen.h): up to two adapters with their outputs, what Windows' display settings say of them, and
 * windows that are only numbers. Nothing of this PC's is looked at. */
#include "fake.h"
#include <dxgi1_6.h>

/* One object is each of its interfaces, since every one has all of the one before. */
typedef struct Output {
    const IDXGIOutput6Vtbl* vtbl;
    struct Adapter* on;
    uint64_t monitor;
    RECT at;
    uint32_t rotation, space, white; /* by DXGI's numbers, and Windows' for the white */
    uint32_t knows;                  /* the last IDXGIOutput it is: 0, 1, 5 or 6 */
    ID3D11Texture2D* shows;
    wchar_t name[32];
} Output;

typedef struct Adapter {
    const IDXGIAdapter1Vtbl* vtbl;
    int64_t luid;
    Output outputs[4];
    UINT count;
} Adapter;

/* Knows the displays as they were when it was made. */
typedef struct Factory {
    const IDXGIFactory1Vtbl* vtbl;
    LONG refs, since;
} Factory;

typedef struct Window {
    uint64_t window, monitor;
    int32_t width, height;
    uint32_t affinity;
} Window;

static const ScreenSystem* own; /* Windows', while this one is in its place */
static Adapter adapters[2];
static Window windows[2];
static LONG held, changes, wrong;
static HRESULT refusal;
static uint32_t refusals;
static uint32_t asked[8]; /* how often, which way, how many formats, and those */

static HRESULT nothing(void) { return E_NOTIMPL; }
#define NO(slot) .slot = (void*)nothing

static ULONG STDMETHODCALLTYPE thing_add(void* self) { return (void)self, (ULONG)++held; }
static ULONG STDMETHODCALLTYPE thing_release(void* self) { return (void)self, (ULONG)--held; }

/* The outputs. */

static HRESULT STDMETHODCALLTYPE output_query(IDXGIOutput6* self, REFIID iid, void** out) {
    Output* o = (Output*)self;
    uint32_t needs = IsEqualIID(iid, &IID_IDXGIOutput)    ? 0
                     : IsEqualIID(iid, &IID_IDXGIOutput1) ? 1
                     : IsEqualIID(iid, &IID_IDXGIOutput5) ? 5
                     : IsEqualIID(iid, &IID_IDXGIOutput6) ? 6
                                                          : 99;
    *out = NULL;
    if (needs > o->knows) return E_NOINTERFACE;
    held++;
    *out = self;
    return S_OK;
}

/* A program that hasn't said it knows of displays with scales of their own is told other sizes. */
static int sees(void) {
    return AreDpiAwarenessContextsEqual(GetThreadDpiAwarenessContext(), DPI_AWARENESS_CONTEXT_PER_MONITOR_AWARE_V2) != 0;
}

static HRESULT STDMETHODCALLTYPE output_desc(IDXGIOutput6* self, DXGI_OUTPUT_DESC* out) {
    Output* o = (Output*)self;
    ZeroMemory(out, sizeof *out);
    lstrcpyW(out->DeviceName, o->name);
    out->DesktopCoordinates = o->at;
    if (!sees()) out->DesktopCoordinates.right = out->DesktopCoordinates.left + 1;
    out->AttachedToDesktop = TRUE;
    out->Rotation = (DXGI_MODE_ROTATION)o->rotation;
    out->Monitor = (HMONITOR)(uintptr_t)o->monitor;
    return S_OK;
}

static HRESULT STDMETHODCALLTYPE output_desc1(IDXGIOutput6* self, DXGI_OUTPUT_DESC1* out) {
    ZeroMemory(out, sizeof *out);
    out->ColorSpace = (DXGI_COLOR_SPACE_TYPE)((Output*)self)->space;
    return S_OK;
}

static HRESULT duplicate(Output* o, IUnknown* device, uint32_t way, UINT count, const DXGI_FORMAT* formats,
                         IDXGIOutputDuplication** out) {
    *out = NULL;
    asked[0]++;
    asked[1] = way;
    asked[2] = count;
    for (UINT i = 0; i < count && i < 4; i++) asked[3 + i] = (uint32_t)formats[i];
    if (!device || !sees()) wrong++;
    if (refusals && refusals--) return refusal;
    return fake_duplicate(o->shows, out);
}
static HRESULT STDMETHODCALLTYPE output_duplicate(IDXGIOutput6* self, IUnknown* device, IDXGIOutputDuplication** out) {
    return duplicate((Output*)self, device, 1, 0, NULL, out);
}
static HRESULT STDMETHODCALLTYPE output_duplicate1(IDXGIOutput6* self, IUnknown* device, UINT flags, UINT count,
                                                   const DXGI_FORMAT* formats, IDXGIOutputDuplication** out) {
    if (flags) wrong++;
    return duplicate((Output*)self, device, 5, count, formats, out);
}

static const IDXGIOutput6Vtbl output_vtbl = {
    .QueryInterface = output_query,
    .AddRef = (void*)thing_add,
    .Release = (void*)thing_release,
    .GetDesc = output_desc,
    .DuplicateOutput = output_duplicate,
    .DuplicateOutput1 = output_duplicate1,
    .GetDesc1 = output_desc1,
    NO(GetParent),
    NO(GetDisplayModeList),
    NO(SetGammaControl),
};

/* The adapters, and what gives them. */

static HRESULT STDMETHODCALLTYPE adapter_outputs(IDXGIAdapter1* self, UINT i, IDXGIOutput** out) {
    Adapter* a = (Adapter*)self;
    *out = NULL;
    if (i >= a->count) return DXGI_ERROR_NOT_FOUND;
    held++;
    *out = (IDXGIOutput*)&a->outputs[i];
    return S_OK;
}
static HRESULT STDMETHODCALLTYPE adapter_desc(IDXGIAdapter1* self, DXGI_ADAPTER_DESC1* out) {
    ZeroMemory(out, sizeof *out);
    out->AdapterLuid.LowPart = (DWORD)((Adapter*)self)->luid;
    out->AdapterLuid.HighPart = (LONG)(((Adapter*)self)->luid >> 32);
    return S_OK;
}

static const IDXGIAdapter1Vtbl adapter_vtbl = {
    NO(QueryInterface),
    .AddRef = (void*)thing_add,
    .Release = (void*)thing_release,
    .EnumOutputs = adapter_outputs,
    .GetDesc1 = adapter_desc,
};

static ULONG STDMETHODCALLTYPE factory_release(IDXGIFactory1* self) {
    held--;
    LONG left = --((Factory*)self)->refs;
    if (!left) wm_free(self);
    return (ULONG)left;
}
static HRESULT STDMETHODCALLTYPE factory_adapters(IDXGIFactory1* self, UINT i, IDXGIAdapter1** out) {
    (void)self;
    *out = NULL;
    if (i >= ARRAYSIZE(adapters)) return DXGI_ERROR_NOT_FOUND;
    held++;
    *out = (IDXGIAdapter1*)&adapters[i];
    return S_OK;
}
static BOOL STDMETHODCALLTYPE factory_current(IDXGIFactory1* self) { return ((Factory*)self)->since == changes; }

static const IDXGIFactory1Vtbl factory_vtbl = {
    NO(QueryInterface),
    NO(AddRef),
    .Release = factory_release,
    .EnumAdapters1 = factory_adapters,
    .IsCurrent = factory_current,
};

static HRESULT WINAPI displays(REFIID iid, void** out) {
    *out = NULL;
    if (!IsEqualIID(iid, &IID_IDXGIFactory1)) return E_NOINTERFACE;
    Factory* f = wm_alloc(sizeof *f);
    if (!f) return E_OUTOFMEMORY;
    *f = (Factory){&factory_vtbl, 1, changes};
    held++;
    *out = f;
    return S_OK;
}

/* Windows' display settings. They list the displays the other way round, as they may. */

enum { SOURCE = 10, TARGET = 20 };

static Output* nth(uint32_t n) {
    for (size_t i = 0; i < ARRAYSIZE(adapters); i++) {
        if (n < adapters[i].count) return &adapters[i].outputs[n];
        n -= adapters[i].count;
    }
    return NULL;
}
static uint32_t output_count(void) { return adapters[0].count + adapters[1].count; }

static LONG WINAPI config_sizes(UINT32 flags, UINT32* paths, UINT32* modes) {
    if (flags != QDC_ONLY_ACTIVE_PATHS) wrong++;
    *paths = output_count();
    *modes = 1;
    return ERROR_SUCCESS;
}
static LONG WINAPI config(UINT32 flags, UINT32* paths, DISPLAYCONFIG_PATH_INFO* path, UINT32* modes, DISPLAYCONFIG_MODE_INFO* mode,
                          DISPLAYCONFIG_TOPOLOGY_ID* topology) {
    uint32_t count = output_count();
    (void)mode;
    if (flags != QDC_ONLY_ACTIVE_PATHS || topology || !*modes) wrong++;
    if (*paths < count) return ERROR_INSUFFICIENT_BUFFER;
    ZeroMemory(path, count * sizeof *path);
    for (uint32_t i = 0; i < count; i++) {
        path[i].sourceInfo.id = SOURCE + count - 1 - i;
        path[i].targetInfo.id = TARGET + count - 1 - i;
    }
    *paths = count;
    return ERROR_SUCCESS;
}
static LONG WINAPI config_info(DISPLAYCONFIG_DEVICE_INFO_HEADER* what) {
    if (what->type == DISPLAYCONFIG_DEVICE_INFO_GET_SOURCE_NAME) {
        DISPLAYCONFIG_SOURCE_DEVICE_NAME* source = (DISPLAYCONFIG_SOURCE_DEVICE_NAME*)what;
        Output* o = nth(what->id - SOURCE);
        if (!o || what->size != sizeof *source) return ERROR_INVALID_PARAMETER;
        lstrcpyW(source->viewGdiDeviceName, o->name);
        return ERROR_SUCCESS;
    }
    if (what->type == DISPLAYCONFIG_DEVICE_INFO_GET_SDR_WHITE_LEVEL) {
        DISPLAYCONFIG_SDR_WHITE_LEVEL* level = (DISPLAYCONFIG_SDR_WHITE_LEVEL*)what;
        Output* o = nth(what->id - TARGET);
        if (!o || what->size != sizeof *level) return ERROR_INVALID_PARAMETER;
        level->SDRWhiteLevel = o->white;
        return ERROR_SUCCESS;
    }
    return ERROR_NOT_SUPPORTED;
}

/* Windows on them. */

static Window* window_at(HWND window) {
    for (size_t i = 0; i < ARRAYSIZE(windows); i++)
        if (window && windows[i].window == (uint64_t)(uintptr_t)window) return &windows[i];
    return NULL;
}
static BOOL WINAPI is_window(HWND window) { return window_at(window) != NULL; }
static HMONITOR WINAPI monitor_of(HWND window, DWORD otherwise) {
    Window* w = window_at(window);
    if (otherwise != MONITOR_DEFAULTTONEAREST) wrong++;
    return w ? (HMONITOR)(uintptr_t)w->monitor : NULL;
}
static BOOL WINAPI affinity(HWND window, DWORD* out) {
    Window* w = window_at(window);
    if (w) *out = w->affinity;
    return w != NULL;
}

static Output* output_at(uint64_t monitor) {
    for (uint32_t i = 0; i < output_count(); i++)
        if (nth(i)->monitor == monitor) return nth(i);
    return NULL;
}

HRESULT fake_target(HWND window, HMONITOR display, ID3D11Texture2D** shows, int32_t* width, int32_t* height) {
    Window* w = window_at(window);
    Output* o = output_at(w ? w->monitor : (uint64_t)(uintptr_t)display);
    if (refusals && refusals--) return refusal;
    if (!o || (window && !w)) return E_INVALIDARG;
    *shows = o->shows;
    *width = w ? w->width : o->at.right - o->at.left;
    *height = w ? w->height : o->at.bottom - o->at.top;
    return S_OK;
}

/* What the test calls. */

/* Puts this system in Windows' place, with no display and no window. */
void fake_system(void) {
    static const ScreenSystem system = {displays, fake_factory, config_sizes, config, config_info, is_window, monitor_of, affinity};
    adapters[0].vtbl = adapters[1].vtbl = &adapter_vtbl;
    own = wmc_system;
    wmc_system = &system;
}

/* A display on one of the two adapters, whose number is `luid`: a new one, or the one that is `monitor`
 * as it is from now on. `box` is its left, top, right and bottom. Its frames show `t`. */
void fake_display(uint32_t on, int64_t luid, uint64_t monitor, const int32_t* box, uint32_t rotation, uint32_t space, uint32_t white,
                  uint32_t knows, Tex11* t) {
    Adapter* a = &adapters[on];
    Output* o = output_at(monitor);
    a->luid = luid;
    if (!o) {
        o = &a->outputs[a->count++];
        wsprintfW(o->name, L"\\\\.\\DISPLAY%u", output_count());
    }
    ID3D11Texture2D_AddRef(t->tex);
    WM_RELEASE(o->shows);
    o->vtbl = &output_vtbl;
    o->monitor = monitor;
    o->at = (RECT){box[0], box[1], box[2], box[3]};
    o->rotation = rotation;
    o->space = space;
    o->white = white;
    o->knows = knows;
    o->shows = t->tex;
}

/* Something about the displays is another than it was. */
void fake_change(void) { changes++; }

static void unplug(void) {
    for (uint32_t i = 0; i < output_count(); i++) WM_RELEASE(nth(i)->shows);
    for (size_t i = 0; i < ARRAYSIZE(adapters); i++) adapters[i].count = 0;
}

/* All displays go. */
void fake_unplug(void) {
    unplug();
    changes++;
}

/* The one or the other window: its number, or 0 for none, the display it's on, its size, and what it
 * asked with SetWindowDisplayAffinity. */
void fake_window(uint32_t which, uint64_t window, uint64_t monitor, int32_t width, int32_t height, uint32_t as) {
    windows[which] = (Window){window, monitor, width, height, as};
}

/* The next so many times that something is to be captured, that fails with `code`. */
void fake_refuses(int32_t code, uint32_t times) {
    refusal = code;
    refusals = times;
}

/* How often a duplication was asked for, and of the last: by which IDXGIOutput, how many formats it
 * may have, and up to four of them. */
void fake_asked(uint32_t* out) { memcpy(out, asked, sizeof asked); }

/* Puts Windows' own back, and frees all this made. Says how much was still held or used wrongly. */
int32_t fake_system_over(void) {
    LONG still = held + wrong + fake_captures_over();
    wmc_system = own;
    unplug();
    ZeroMemory(windows, sizeof windows);
    ZeroMemory(asked, sizeof asked);
    held = wrong = 0;
    refusals = 0;
    return still;
}
