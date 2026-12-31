/* Handles, COM apartments, reference counts, events, the performance counter and the text of an
 * HRESULT: what every Windows API in this package stands on. winmedia.calx wraps it. */
#include "win.h"
#include <limits.h>
#include <objbase.h>

static volatile LONG64 counts[WM_KINDS];

void wm_count(int kind, int by) { InterlockedExchangeAdd64(&counts[kind], by); }

int64_t wm_counted(int32_t kind) {
    if (kind < 0 || kind >= WM_KINDS) return 0;
    return InterlockedCompareExchange64(&counts[kind], 0, 0);
}

HRESULT wm_last(void) {
    DWORD e = GetLastError();
    return e == ERROR_SUCCESS ? E_FAIL : HRESULT_FROM_WIN32(e);
}

HMODULE wm_system_dll(const wchar_t* name) {
    return LoadLibraryExW(name, NULL, LOAD_LIBRARY_SEARCH_SYSTEM32);
}

void* wm_alloc(size_t n) { return HeapAlloc(GetProcessHeap(), HEAP_ZERO_MEMORY, n); }

void wm_free(void* p) {
    if (p) HeapFree(GetProcessHeap(), 0, p);
}

wchar_t* wm_wide(const uint8_t* text, size_t n) {
    if (n > INT_MAX / 2) return NULL;
    int units = n ? MultiByteToWideChar(CP_UTF8, MB_ERR_INVALID_CHARS, (const char*)text, (int)n, NULL, 0) : 0;
    if (n && !units) return NULL;
    wchar_t* out = wm_alloc(((size_t)units + 1) * sizeof(wchar_t));
    if (out && units) MultiByteToWideChar(CP_UTF8, MB_ERR_INVALID_CHARS, (const char*)text, (int)n, out, units);
    return out;
}

uint32_t wm_thread(void) { return GetCurrentThreadId(); }

/* The system's words for `hr`, as UTF-8, without the end of the line it puts after them. Gives how
 * many bytes it wrote, 0 for a code the system has no words for. */
size_t wm_error_text(int32_t hr, uint8_t* out, size_t room) {
    wchar_t text[512];
    DWORD n = FormatMessageW(FORMAT_MESSAGE_FROM_SYSTEM | FORMAT_MESSAGE_IGNORE_INSERTS, NULL, (DWORD)hr, 0, text,
                             512, NULL);
    while (n && (text[n - 1] <= L' ' || text[n - 1] == L'.')) n--;
    if (!n || room > INT_MAX) return 0;
    int bytes = WideCharToMultiByte(CP_UTF8, 0, text, (int)n, (char*)out, (int)room, NULL, NULL);
    return bytes > 0 ? (size_t)bytes : 0;
}

/* Handles. */

int32_t wm_handle_close(uintptr_t h) {
    if (!CloseHandle((HANDLE)h)) return wm_last();
    wm_count(WM_HANDLES, -1);
    return S_OK;
}

/* Counts a handle made elsewhere that this package closes from now on. */
void wm_handle_taken(void) { wm_count(WM_HANDLES, 1); }

int32_t wm_handle_share(uintptr_t h, uintptr_t* out) {
    HANDLE me = GetCurrentProcess();
    HANDLE copy = NULL;
    *out = 0;
    if (!DuplicateHandle(me, (HANDLE)h, me, &copy, 0, FALSE, DUPLICATE_SAME_ACCESS)) return wm_last();
    wm_count(WM_HANDLES, 1);
    *out = (uintptr_t)copy;
    return S_OK;
}

/* Events. */

int32_t wm_event_new(int32_t manual, int32_t set, uintptr_t* out) {
    HANDLE h = CreateEventW(NULL, manual != 0, set != 0, NULL);
    *out = (uintptr_t)h;
    if (!h) return wm_last();
    wm_count(WM_HANDLES, 1);
    return S_OK;
}

int32_t wm_event_set(uintptr_t h) { return SetEvent((HANDLE)h) ? S_OK : wm_last(); }
int32_t wm_event_reset(uintptr_t h) { return ResetEvent((HANDLE)h) ? S_OK : wm_last(); }

/* Waits until one of `n` handles is signaled, at most `ms` milliseconds or for ever for 0xffffffff.
 * `which` is the first of them that is, or -1 if the time ran out. */
int32_t wm_wait(const uintptr_t* handles, size_t n, uint32_t ms, int32_t* which) {
    *which = -1;
    if (n == 0 || n > MAXIMUM_WAIT_OBJECTS) return E_INVALIDARG;
    DWORD got = WaitForMultipleObjects((DWORD)n, (const HANDLE*)handles, FALSE, ms);
    if (got == WAIT_TIMEOUT) return S_OK;
    if (got < WAIT_OBJECT_0 + n) {
        *which = (int32_t)(got - WAIT_OBJECT_0);
        return S_OK;
    }
    if (got >= WAIT_ABANDONED_0 && got < WAIT_ABANDONED_0 + n) {
        *which = (int32_t)(got - WAIT_ABANDONED_0);
        return S_OK;
    }
    return wm_last();
}

/* COM. An apartment is the thread's own, so its record keeps which thread that is. */

typedef struct Apartment {
    DWORD thread;
} Apartment;

int32_t wm_com_start(int32_t single, void** out) {
    *out = NULL;
    Apartment* a = wm_alloc(sizeof *a);
    if (!a) return E_OUTOFMEMORY;
    HRESULT hr = CoInitializeEx(NULL, single ? COINIT_APARTMENTTHREADED : COINIT_MULTITHREADED);
    if (FAILED(hr)) {
        wm_free(a);
        return hr;
    }
    a->thread = GetCurrentThreadId();
    wm_count(WM_APARTMENTS, 1);
    *out = a;
    return hr;
}

/* Ends what wm_com_start started, on the thread it did. Any other is refused and changes nothing. */
int32_t wm_com_end(void* apartment) {
    Apartment* a = apartment;
    if (a->thread != GetCurrentThreadId()) return RPC_E_WRONG_THREAD;
    CoUninitialize();
    wm_count(WM_APARTMENTS, -1);
    wm_free(a);
    return S_OK;
}

/* 0 for no apartment, 1 for the multithreaded one, 2 for a single-threaded one. */
int32_t wm_com_model(void) {
    APTTYPE type;
    APTTYPEQUALIFIER how;
    if (FAILED(CoGetApartmentType(&type, &how))) return 0;
    if (type == APTTYPE_MTA && how == APTTYPEQUALIFIER_IMPLICIT_MTA) return 0;
    return type == APTTYPE_MTA || type == APTTYPE_NA ? 1 : 2;
}

uint32_t wm_add_ref(void* object) {
    wm_count(WM_REFS, 1);
    return IUnknown_AddRef((IUnknown*)object);
}

uint32_t wm_release(void* object) {
    wm_count(WM_REFS, -1);
    return IUnknown_Release((IUnknown*)object);
}

/* Counts a reference another function gave, which this package releases from now on. */
void wm_ref_taken(void) { wm_count(WM_REFS, 1); }

/* How many references the object has: what a balanced pair says. */
uint32_t wm_ref_count(void* object) {
    IUnknown_AddRef((IUnknown*)object);
    return IUnknown_Release((IUnknown*)object);
}

/* Counts a thread-bound object dropped on another thread, which is left alone rather than released
 * there. */
void wm_ref_stranded(void) {
    wm_count(WM_REFS, -1);
    wm_count(WM_STRANDED, 1);
}

int32_t wm_query(void* object, const uint32_t* iid, void** out) {
    GUID id;
    CopyMemory(&id, iid, sizeof id);
    *out = NULL;
    HRESULT hr = IUnknown_QueryInterface((IUnknown*)object, &id, out);
    if (SUCCEEDED(hr)) wm_count(WM_REFS, 1);
    return hr;
}

/* The performance counter. */

int64_t wm_ticks(void) {
    LARGE_INTEGER t;
    QueryPerformanceCounter(&t);
    return t.QuadPart;
}

int64_t wm_tick_rate(void) {
    LARGE_INTEGER f;
    QueryPerformanceFrequency(&f);
    return f.QuadPart;
}
