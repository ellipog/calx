/* COM objects that stand in for Windows' own under c/capture.c: a duplication, and a capture item
 * with its frame pool, session and frames. A test says what they answer. They count what's taken and
 * given back, and call out of order, a frame that's given back twice included, as a mistake. */
#include "fake.h"
#include "narrow.h"
#include <windows.foundation.metadata.h>

typedef __x_ABI_CWindows_CFoundation_CIClosable Closable;
typedef __x_ABI_CWindows_CGraphics_CDirectX_CDirect3D11_CIDirect3DSurface Surface;
#define FRAME_ARRIVED __FITypedEventHandler_2_Windows__CGraphics__CCapture__CDirect3D11CaptureFramePool_IInspectable
#define ITEM_CLOSED __FITypedEventHandler_2_Windows__CGraphics__CCapture__CGraphicsCaptureItem_IInspectable

/* The one that was made last, for a test whose capture made it. */
static void* last;
uintptr_t fake_last(void) { return (uintptr_t)last; }

static HRESULT nothing(void) { return E_NOTIMPL; }
#define NO(slot) .slot = (void*)nothing

/* Desktop Duplication. */

typedef struct FakeDup {
    const IDXGIOutputDuplicationVtbl* vtbl;
    LONG refs;
    ID3D11Texture2D* tex;
    HRESULT answer;
    DXGI_OUTDUPL_FRAME_INFO info;
    DXGI_OUTDUPL_POINTER_SHAPE_INFO shape;
    uint8_t bytes[64];
    int held, taken, returned, mistakes;
    struct FakeDup* before; /* another that the system made */
} FakeDup;

static HRESULT STDMETHODCALLTYPE dup_query(IDXGIOutputDuplication* self, REFIID iid, void** out) {
    (void)self;
    (void)iid;
    *out = NULL;
    return E_NOINTERFACE;
}
static ULONG STDMETHODCALLTYPE dup_add(IDXGIOutputDuplication* self) { return (ULONG)++((FakeDup*)self)->refs; }
static ULONG STDMETHODCALLTYPE dup_release(IDXGIOutputDuplication* self) {
    FakeDup* f = (FakeDup*)self;
    /* Letting go of it with a frame in hand is as wrong as not giving the frame back. */
    if (f->refs == 2 && f->held) f->mistakes++;
    return (ULONG)--f->refs;
}

static HRESULT STDMETHODCALLTYPE dup_acquire(IDXGIOutputDuplication* self, UINT ms, DXGI_OUTDUPL_FRAME_INFO* info,
                                             IDXGIResource** res) {
    FakeDup* f = (FakeDup*)self;
    (void)ms;
    *res = NULL;
    if (f->held) f->mistakes++;
    if (f->answer != S_OK) return f->answer;
    f->held = 1;
    f->taken++;
    *info = f->info;
    return ID3D11Texture2D_QueryInterface(f->tex, &IID_IDXGIResource, (void**)res);
}

static HRESULT STDMETHODCALLTYPE dup_shape(IDXGIOutputDuplication* self, UINT room, void* out, UINT* need,
                                           DXGI_OUTDUPL_POINTER_SHAPE_INFO* info) {
    FakeDup* f = (FakeDup*)self;
    if (!f->held || room != f->info.PointerShapeBufferSize) f->mistakes++;
    *need = f->info.PointerShapeBufferSize;
    if (room < *need) return DXGI_ERROR_MORE_DATA;
    memcpy(out, f->bytes, *need);
    *info = f->shape;
    return S_OK;
}

static HRESULT STDMETHODCALLTYPE dup_return(IDXGIOutputDuplication* self) {
    FakeDup* f = (FakeDup*)self;
    if (!f->held) f->mistakes++;
    f->held = 0;
    f->returned++;
    return f->answer == DXGI_ERROR_ACCESS_LOST ? f->answer : S_OK;
}

static const IDXGIOutputDuplicationVtbl dup_vtbl = {
    .QueryInterface = dup_query,
    .AddRef = dup_add,
    .Release = dup_release,
    NO(SetPrivateData),
    NO(SetPrivateDataInterface),
    NO(GetPrivateData),
    NO(GetParent),
    NO(GetDesc),
    .AcquireNextFrame = dup_acquire,
    NO(GetFrameDirtyRects),
    NO(GetFrameMoveRects),
    .GetFramePointerShape = dup_shape,
    NO(MapDesktopSurface),
    NO(UnMapDesktopSurface),
    .ReleaseFrame = dup_return,
};

/* One whose frames show `tex`. The test has a reference too. */
static FakeDup* make_dup(ID3D11Texture2D* tex) {
    FakeDup* f = wm_alloc(sizeof *f);
    last = f;
    if (!f) return NULL;
    f->vtbl = &dup_vtbl;
    f->refs = 2;
    f->tex = tex;
    ID3D11Texture2D_AddRef(f->tex);
    f->answer = DXGI_ERROR_WAIT_TIMEOUT;
    return f;
}

/* Puts one under `x`, whose frames show `t`. */
int32_t fake_dup_new(Dup* x, Dev11* d, Tex11* t) {
    FakeDup* f = make_dup(t->tex);
    return f ? wmc_dup_adopt(x, d, (IDXGIOutputDuplication*)f) : E_OUTOFMEMORY;
}

/* Those that the made-up system gave out. */
static FakeDup* dups;

HRESULT fake_duplicate(ID3D11Texture2D* tex, IDXGIOutputDuplication** out) {
    FakeDup* f = make_dup(tex);
    if (!f) return E_OUTOFMEMORY;
    f->before = dups;
    dups = f;
    *out = (IDXGIOutputDuplication*)f;
    return S_OK;
}

/* What it answers from now on. `present` and `mouse` are when the picture and the pointer changed, or
 * 0 where they didn't. */
void fake_dup_say(FakeDup* f, int32_t answer, int64_t present, int64_t mouse, int32_t x, int32_t y, uint32_t visible,
                  uint32_t frames, uint32_t protected_) {
    f->answer = answer;
    ZeroMemory(&f->info, sizeof f->info);
    f->info.LastPresentTime.QuadPart = present;
    f->info.LastMouseUpdateTime.QuadPart = mouse;
    f->info.PointerPosition.Position.x = x;
    f->info.PointerPosition.Position.y = y;
    f->info.PointerPosition.Visible = visible;
    f->info.AccumulatedFrames = frames;
    f->info.ProtectedContentMaskedOut = protected_;
}

/* A new cursor with the next frame. */
void fake_dup_shape(FakeDup* f, uint32_t type, uint32_t width, uint32_t height, uint32_t pitch, const uint8_t* bytes, size_t n) {
    f->shape = (DXGI_OUTDUPL_POINTER_SHAPE_INFO){.Type = type, .Width = width, .Height = height, .Pitch = pitch};
    f->info.PointerShapeBufferSize = (UINT)n;
    memcpy(f->bytes, bytes, n);
}

/* Taken, given back, mistakes, and how many hold it besides the test. */
void fake_dup_counts(FakeDup* f, int32_t* out) {
    out[0] = f->taken;
    out[1] = f->returned;
    out[2] = f->mistakes;
    out[3] = f->refs - 1;
}

void fake_dup_free(FakeDup* f) {
    ID3D11Texture2D_Release(f->tex);
    wm_free(f);
}

/* Windows Graphics Capture. One struct has all its objects, each at an offset of its own, and one
 * count for the lot. */

typedef struct FakeWgc {
    struct FakeWgc* before; /* another that the system made */
    const void* item;
    const void* pool;
    const void* session;
    const void* frame;
    const void* frame_closable;
    const void* surface;
    const void* access;
    const void* session_closable;
    const void* pool_closable;
    const void* session2;
    LONG refs;
    ID3D11Texture2D* tex;
    int32_t width, height; /* of what's in the frame */
    int64_t time;
    int waiting, held, taken, returned, mistakes, session_closed, pool_closed, heard, has_session;
    int32_t made_width, made_height, made_format, made;
    int64_t asked[8]; /* see fake_wgc_asked */
    FRAME_ARRIVED *arrived, *late, *calling; /* `calling` and `closing` are held for a call, as Windows does */
    ITEM_CLOSED *closed, *closing;
} FakeWgc;

/* Whether a session can leave the cursor out, as from Windows 10 2004 on. */
static int cursors = 1;

#define OF(self, field) ((FakeWgc*)((char*)(self) - offsetof(FakeWgc, field)))
#define COUNTED(field)                                                                                    \
    static ULONG STDMETHODCALLTYPE field##_add(void* self) { return (ULONG)++OF(self, field)->refs; }     \
    static ULONG STDMETHODCALLTYPE field##_release(void* self) { return (ULONG)--OF(self, field)->refs; } \
    static HRESULT STDMETHODCALLTYPE field##_query(void* self, REFIID iid, void** out) {                  \
        return query(OF(self, field), &OF(self, field)->field, iid, out);                                 \
    }
#define UNKNOWN(field) .QueryInterface = (void*)field##_query, .AddRef = (void*)field##_add, .Release = (void*)field##_release

static HRESULT query(FakeWgc* f, void* from, REFIID iid, void** out) {
    *out = NULL;
    if (IsEqualIID(iid, &IID___x_ABI_CWindows_CFoundation_CIClosable))
        *out = from == &f->frame ? (void*)&f->frame_closable : from == &f->session ? (void*)&f->session_closable : from == &f->pool ? (void*)&f->pool_closable : NULL;
    if (IsEqualIID(iid, &NIID_DxgiAccess) && from == &f->surface) *out = &f->access;
    if (IsEqualIID(iid, &IID___x_ABI_CWindows_CGraphics_CCapture_CIGraphicsCaptureSession2) && from == &f->session && cursors)
        *out = &f->session2;
    if (!*out) return E_NOINTERFACE;
    f->refs++;
    return S_OK;
}

COUNTED(item)
COUNTED(pool)
COUNTED(session)
COUNTED(frame)
COUNTED(frame_closable)
COUNTED(surface)
COUNTED(access)
COUNTED(session_closable)
COUNTED(pool_closable)
COUNTED(session2)

/* What the system is asked for: the window or 0, the display or 0, a pool's width, height, format and
 * number of frames, whether the cursor is drawn, or -1 if that isn't said, and how often it's started. */
enum { WINDOW, DISPLAY, WIDTH, HEIGHT, FORMAT, FRAMES, CURSOR, STARTS };

static HRESULT STDMETHODCALLTYPE item_size(void* self, __x_ABI_CWindows_CGraphics_CSizeInt32* out) {
    FakeWgc* f = OF(self, item);
    out->Width = f->width;
    out->Height = f->height;
    return S_OK;
}
static HRESULT STDMETHODCALLTYPE pool_session(void* self, CaptureItem* item, CaptureSession** out) {
    FakeWgc* f = OF(self, pool);
    if (item != (CaptureItem*)&f->item) f->mistakes++;
    f->has_session = 1;
    f->refs++;
    *out = (CaptureSession*)&f->session;
    return S_OK;
}
static HRESULT STDMETHODCALLTYPE session_start(void* self) {
    FakeWgc* f = OF(self, session);
    /* Frames may come at once, so whoever wants them listens already. */
    if (f->session_closed || f->heard != 2) f->mistakes++;
    f->asked[STARTS]++;
    return S_OK;
}
static HRESULT STDMETHODCALLTYPE session2_cursor(void* self, boolean on) {
    FakeWgc* f = OF(self, session2);
    if (f->asked[STARTS]) f->mistakes++;
    f->asked[CURSOR] = on;
    return S_OK;
}

static HRESULT STDMETHODCALLTYPE item_add_closed(void* self, ITEM_CLOSED* handler, EventRegistrationToken* token) {
    FakeWgc* f = OF(self, item);
    f->closed = handler;
    handler->lpVtbl->AddRef(handler);
    f->heard++;
    token->value = 7;
    return S_OK;
}
static HRESULT STDMETHODCALLTYPE item_remove_closed(void* self, EventRegistrationToken token) {
    FakeWgc* f = OF(self, item);
    if (token.value != 7 || !f->closed) f->mistakes++;
    if (f->closed) f->closed->lpVtbl->Release(f->closed);
    f->closed = NULL;
    f->heard--;
    return S_OK;
}

static HRESULT STDMETHODCALLTYPE pool_add_arrived(void* self, FRAME_ARRIVED* handler, EventRegistrationToken* token) {
    FakeWgc* f = OF(self, pool);
    f->arrived = handler;
    handler->lpVtbl->AddRef(handler);
    f->heard++;
    token->value = 9;
    return S_OK;
}
static HRESULT STDMETHODCALLTYPE pool_remove_arrived(void* self, EventRegistrationToken token) {
    FakeWgc* f = OF(self, pool);
    if (token.value != 9 || !f->arrived) f->mistakes++;
    /* Kept, for a call that comes late. */
    f->late = f->arrived;
    f->arrived = NULL;
    f->heard--;
    return S_OK;
}

static HRESULT STDMETHODCALLTYPE pool_next(void* self, CaptureFrame** out) {
    FakeWgc* f = OF(self, pool);
    *out = NULL;
    if (f->held || f->pool_closed) f->mistakes++;
    if (!f->waiting) return S_OK;
    f->waiting = 0;
    f->held = 1;
    f->taken++;
    f->refs++;
    *out = (CaptureFrame*)&f->frame;
    return S_OK;
}

static HRESULT STDMETHODCALLTYPE pool_recreate(void* self, CaptureDevice* device, int32_t format, INT32 number,
                                               __x_ABI_CWindows_CGraphics_CSizeInt32 size) {
    FakeWgc* f = OF(self, pool);
    (void)device;
    if (f->held || number != 2) f->mistakes++;
    f->made++;
    f->made_width = size.Width;
    f->made_height = size.Height;
    f->made_format = format;
    return S_OK;
}

static HRESULT STDMETHODCALLTYPE frame_surface(void* self, Surface** out) {
    FakeWgc* f = OF(self, frame);
    if (!f->held) f->mistakes++;
    f->refs++;
    *out = (Surface*)&f->surface;
    return S_OK;
}
static HRESULT STDMETHODCALLTYPE frame_time(void* self, __x_ABI_CWindows_CFoundation_CTimeSpan* out) {
    out->Duration = OF(self, frame)->time;
    return S_OK;
}
static HRESULT STDMETHODCALLTYPE frame_size(void* self, __x_ABI_CWindows_CGraphics_CSizeInt32* out) {
    out->Width = OF(self, frame)->width;
    out->Height = OF(self, frame)->height;
    return S_OK;
}
static HRESULT STDMETHODCALLTYPE frame_close(void* self) {
    FakeWgc* f = OF(self, frame_closable);
    if (!f->held) f->mistakes++;
    f->held = 0;
    f->returned++;
    return S_OK;
}
static HRESULT STDMETHODCALLTYPE session_close(void* self) {
    FakeWgc* f = OF(self, session_closable);
    if (f->session_closed++ || f->held) f->mistakes++;
    return S_OK;
}
static HRESULT STDMETHODCALLTYPE pool_close(void* self) {
    FakeWgc* f = OF(self, pool_closable);
    if (f->pool_closed++ || f->held) f->mistakes++;
    return S_OK;
}
static HRESULT STDMETHODCALLTYPE access_get(void* self, REFIID iid, void** out) {
    return ID3D11Texture2D_QueryInterface(OF(self, access)->tex, iid, out);
}

static const __x_ABI_CWindows_CGraphics_CCapture_CIGraphicsCaptureItemVtbl item_vtbl = {
    UNKNOWN(item), .get_Size = (void*)item_size, .add_Closed = (void*)item_add_closed, .remove_Closed = (void*)item_remove_closed};
static const __x_ABI_CWindows_CGraphics_CCapture_CIDirect3D11CaptureFramePoolVtbl pool_vtbl = {
    UNKNOWN(pool), .Recreate = (void*)pool_recreate, .TryGetNextFrame = (void*)pool_next,
    .add_FrameArrived = (void*)pool_add_arrived, .remove_FrameArrived = (void*)pool_remove_arrived,
    .CreateCaptureSession = (void*)pool_session};
static const __x_ABI_CWindows_CGraphics_CCapture_CIGraphicsCaptureSessionVtbl session_vtbl = {
    UNKNOWN(session), .StartCapture = (void*)session_start};
static const __x_ABI_CWindows_CGraphics_CCapture_CIGraphicsCaptureSession2Vtbl session2_vtbl = {
    UNKNOWN(session2), .put_IsCursorCaptureEnabled = (void*)session2_cursor};
static const __x_ABI_CWindows_CGraphics_CCapture_CIDirect3D11CaptureFrameVtbl frame_vtbl = {
    UNKNOWN(frame), .get_Surface = (void*)frame_surface, .get_SystemRelativeTime = (void*)frame_time,
    .get_ContentSize = (void*)frame_size};
static const __x_ABI_CWindows_CFoundation_CIClosableVtbl frame_closable_vtbl = {UNKNOWN(frame_closable),
                                                                                .Close = (void*)frame_close};
static const __x_ABI_CWindows_CFoundation_CIClosableVtbl session_closable_vtbl = {UNKNOWN(session_closable),
                                                                                  .Close = (void*)session_close};
static const __x_ABI_CWindows_CFoundation_CIClosableVtbl pool_closable_vtbl = {UNKNOWN(pool_closable),
                                                                               .Close = (void*)pool_close};
static const __x_ABI_CWindows_CGraphics_CDirectX_CDirect3D11_CIDirect3DSurfaceVtbl surface_vtbl = {UNKNOWN(surface)};
static const NDxgiAccessVtbl access_vtbl = {UNKNOWN(access), .GetInterface = (void*)access_get};

/* One whose frames show `tex`, with no reference to it yet. */
static FakeWgc* make_wgc(ID3D11Texture2D* tex) {
    FakeWgc* f = wm_alloc(sizeof *f);
    last = f;
    if (!f) return NULL;
    f->item = &item_vtbl;
    f->pool = &pool_vtbl;
    f->session = &session_vtbl;
    f->frame = &frame_vtbl;
    f->frame_closable = &frame_closable_vtbl;
    f->surface = &surface_vtbl;
    f->access = &access_vtbl;
    f->session_closable = &session_closable_vtbl;
    f->pool_closable = &pool_closable_vtbl;
    f->session2 = &session2_vtbl;
    f->asked[CURSOR] = -1;
    f->tex = tex;
    ID3D11Texture2D_AddRef(f->tex);
    return f;
}

/* Puts one under `w`, whose frames show `t`. */
int32_t fake_wgc_new(Wgc* w, Dev11* d, Tex11* t) {
    FakeWgc* f = make_wgc(t->tex);
    if (!f) return E_OUTOFMEMORY;
    f->refs = 3;
    return wmc_graphics_adopt(w, d, (CaptureItem*)&f->item, (CapturePool*)&f->pool, (CaptureSession*)&f->session);
}

static DWORD WINAPI ring_arrived(void* f) {
    FRAME_ARRIVED* h = ((FakeWgc*)f)->calling;
    /* Late enough that whoever waits is waiting. */
    Sleep(20);
    ((FakeWgc*)f)->waiting = 1;
    h->lpVtbl->Invoke(h, (CapturePool*)&((FakeWgc*)f)->pool, NULL);
    h->lpVtbl->Release(h);
    return 0;
}

static DWORD WINAPI ring_closed(void* f) {
    ITEM_CLOSED* h = ((FakeWgc*)f)->closing;
    Sleep(20);
    h->lpVtbl->Invoke(h, (CaptureItem*)&((FakeWgc*)f)->item, NULL);
    h->lpVtbl->Release(h);
    return 0;
}

/* A frame with this in it: there already, or arriving on a thread of its own, whose handle this
 * gives, to be waited for with fake_wgc_wait. */
uintptr_t fake_wgc_show(FakeWgc* f, int32_t width, int32_t height, int64_t time, uint32_t later) {
    f->width = width;
    f->height = height;
    f->time = time;
    if (!later) {
        f->waiting = 1;
        return 0;
    }
    f->calling = f->arrived;
    f->calling->lpVtbl->AddRef(f->calling);
    return (uintptr_t)CreateThread(NULL, 0, ring_arrived, f, 0, NULL);
}

/* The target goes, from another thread. */
uintptr_t fake_wgc_end(FakeWgc* f) {
    f->closing = f->closed;
    f->closing->lpVtbl->AddRef(f->closing);
    return (uintptr_t)CreateThread(NULL, 0, ring_closed, f, 0, NULL);
}

void fake_wgc_wait(uintptr_t thread) {
    WaitForSingleObject((HANDLE)thread, INFINITE);
    CloseHandle((HANDLE)thread);
}

/* A call that Windows had begun when the handler was taken off. */
int32_t fake_wgc_late(FakeWgc* f) {
    HRESULT hr = f->late->lpVtbl->Invoke(f->late, NULL, NULL);
    f->late->lpVtbl->Release(f->late);
    f->late = NULL;
    return hr;
}

/* Taken, given back, mistakes, references still held, handlers still on, how often the pool was made
 * again and how large, its format, and how often the session and the pool were closed. */
void fake_wgc_counts(FakeWgc* f, int32_t* out) {
    int32_t all[] = {f->taken,      f->returned,    f->mistakes,    (int32_t)f->refs,  f->heard,      f->made,
                     f->made_width, f->made_height, f->made_format, f->session_closed, f->pool_closed};
    memcpy(out, all, sizeof all);
}

void fake_wgc_free(FakeWgc* f) {
    ID3D11Texture2D_Release(f->tex);
    wm_free(f);
}

/* What was asked for it, by the names above. */
void fake_wgc_asked(FakeWgc* f, int64_t* out) { memcpy(out, f->asked, sizeof f->asked); }

/* The classes that Windows makes captures from. They're there for good, and only counted. */

static FakeWgc* wgcs; /* those that the made-up system gave out */
static LONG classes;

static HRESULT STDMETHODCALLTYPE class_query(void* self, REFIID iid, void** out) {
    (void)self;
    (void)iid;
    *out = NULL;
    return E_NOINTERFACE;
}
static ULONG STDMETHODCALLTYPE class_add(void* self) { return (void)self, (ULONG)++classes; }
static ULONG STDMETHODCALLTYPE class_release(void* self) { return (void)self, (ULONG)--classes; }
#define CLASS .QueryInterface = (void*)class_query, .AddRef = (void*)class_add, .Release = (void*)class_release

static HRESULT item_of(HWND window, HMONITOR display, void** out) {
    ID3D11Texture2D* shows = NULL;
    int32_t width = 0, height = 0;
    *out = NULL;
    HRESULT hr = fake_target(window, display, &shows, &width, &height);
    FakeWgc* f = SUCCEEDED(hr) ? make_wgc(shows) : NULL;
    if (!f) return FAILED(hr) ? hr : E_OUTOFMEMORY;
    f->before = wgcs;
    wgcs = f;
    f->refs = 1;
    f->width = width;
    f->height = height;
    f->asked[WINDOW] = (int64_t)(intptr_t)window;
    f->asked[DISPLAY] = (int64_t)(intptr_t)display;
    *out = &f->item;
    return S_OK;
}
static HRESULT STDMETHODCALLTYPE item_for_window(NItemInterop* self, HWND window, REFIID iid, void** out) {
    (void)self;
    if (!IsEqualIID(iid, &IID___x_ABI_CWindows_CGraphics_CCapture_CIGraphicsCaptureItem)) return E_NOINTERFACE;
    return item_of(window, NULL, out);
}
static HRESULT STDMETHODCALLTYPE item_for_display(NItemInterop* self, HMONITOR display, REFIID iid, void** out) {
    (void)self;
    if (!IsEqualIID(iid, &IID___x_ABI_CWindows_CGraphics_CCapture_CIGraphicsCaptureItem)) return E_NOINTERFACE;
    return item_of(NULL, display, out);
}

/* For the item that was made last. */
static HRESULT STDMETHODCALLTYPE pool_for(void* self, CaptureDevice* device, int32_t format, INT32 frames,
                                          __x_ABI_CWindows_CGraphics_CSizeInt32 size, CapturePool** out) {
    (void)self;
    if (!device || !wgcs) return E_INVALIDARG;
    wgcs->asked[WIDTH] = size.Width;
    wgcs->asked[HEIGHT] = size.Height;
    wgcs->asked[FORMAT] = format;
    wgcs->asked[FRAMES] = frames;
    wgcs->refs++;
    *out = (CapturePool*)&wgcs->pool;
    return S_OK;
}

static int captures = 1; /* whether this Windows can at all */

static HRESULT STDMETHODCALLTYPE is_supported(void* self, boolean* out) {
    (void)self;
    *out = captures != 0;
    return S_OK;
}

static int is_named(HSTRING name, const wchar_t* as) { return !wcscmp(WindowsGetStringRawBuffer(name, NULL), as); }

static HRESULT STDMETHODCALLTYPE has_property(void* self, HSTRING type, HSTRING property, boolean* out) {
    (void)self;
    *out = cursors && is_named(type, L"Windows.Graphics.Capture.GraphicsCaptureSession") &&
           is_named(property, L"IsCursorCaptureEnabled");
    return S_OK;
}

static const NItemInteropVtbl interop_vtbl = {CLASS, .CreateForWindow = item_for_window, .CreateForMonitor = item_for_display};
static const __x_ABI_CWindows_CGraphics_CCapture_CIDirect3D11CaptureFramePoolStatics2Vtbl pools_vtbl = {
    CLASS, .CreateFreeThreaded = (void*)pool_for};
static const __x_ABI_CWindows_CGraphics_CCapture_CIGraphicsCaptureSessionStaticsVtbl sessions_vtbl = {
    CLASS, .IsSupported = (void*)is_supported};
static const __x_ABI_CWindows_CFoundation_CMetadata_CIApiInformationStaticsVtbl api_vtbl = {
    CLASS, .IsPropertyPresent = (void*)has_property};

HRESULT WINAPI fake_factory(HSTRING name, REFIID iid, void** out) {
    static const struct {
        const wchar_t* name;
        const IID* iid;
        const void* vtbl;
    } all[] = {
        {L"Windows.Graphics.Capture.GraphicsCaptureItem", &NIID_ItemInterop, &interop_vtbl},
        {L"Windows.Graphics.Capture.Direct3D11CaptureFramePool",
         &IID___x_ABI_CWindows_CGraphics_CCapture_CIDirect3D11CaptureFramePoolStatics2, &pools_vtbl},
        {L"Windows.Graphics.Capture.GraphicsCaptureSession",
         &IID___x_ABI_CWindows_CGraphics_CCapture_CIGraphicsCaptureSessionStatics, &sessions_vtbl},
        {L"Windows.Foundation.Metadata.ApiInformation", &IID___x_ABI_CWindows_CFoundation_CMetadata_CIApiInformationStatics,
         &api_vtbl},
    };
    static const void* made[ARRAYSIZE(all)];
    *out = NULL;
    for (size_t i = 0; i < ARRAYSIZE(all); i++) {
        if (!is_named(name, all[i].name)) continue;
        if (!IsEqualIID(iid, all[i].iid)) return E_NOINTERFACE;
        made[i] = all[i].vtbl;
        classes++;
        *out = &made[i];
        return S_OK;
    }
    return REGDB_E_CLASSNOTREG;
}

/* Whether this Windows can capture, and can leave the cursor out of it. */
void fake_can(uint32_t capture, uint32_t without_cursor) {
    captures = capture != 0;
    cursors = without_cursor != 0;
}

LONG fake_captures_over(void) {
    LONG wrong = classes;
    while (wgcs) {
        FakeWgc* f = wgcs;
        wgcs = f->before;
        wrong += f->refs + f->mistakes + f->heard + f->held;
        /* Letting go of these isn't enough. */
        if (f->has_session && !f->session_closed) wrong++;
        if (f->asked[FRAMES] && !f->pool_closed) wrong++;
        /* It was heard of, so the test may not have had the late call. */
        if (f->late) f->late->lpVtbl->Release(f->late);
        fake_wgc_free(f);
    }
    while (dups) {
        FakeDup* f = dups;
        dups = f->before;
        wrong += f->refs - 1 + f->mistakes + f->held;
        fake_dup_free(f);
    }
    classes = 0;
    captures = cursors = 1;
    return wrong;
}
