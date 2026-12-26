/* What the package's C files share. Every function Calx calls starts with wm_ and gives an HRESULT
 * as an int32_t unless it says otherwise; what it makes comes back through its last parameter, and
 * is null when it fails. */
#pragma once
#include <windows.h>
#include <stddef.h>
#include <stdint.h>

/* What the package holds open, counted as it's opened and closed, for a program or a test to see
 * that it all went back. A device counts as closed only once Windows says its last reference went,
 * so one left behind in a C file shows there. */
enum { WM_HANDLES, WM_REFS, WM_APARTMENTS, WM_STRANDED, WM_DEVICES, WM_KINDS };
void wm_count(int kind, int by);

/* GetLastError() as an HRESULT, and E_FAIL where a call failed without setting it. */
HRESULT wm_last(void);

/* A DLL of the system's own folder, found nowhere else, or null. */
HMODULE wm_system_dll(const wchar_t* name);

/* UTF-8 without a NUL as UTF-16 with one, to give back with wm_free, or null for bad UTF-8 or no
 * memory. */
wchar_t* wm_wide(const uint8_t* text, size_t n);

/* Zeroed memory, and giving it back. */
void* wm_alloc(size_t n);
void wm_free(void* p);

/* Releases the COM object `p` holds, if any, and forgets it. */
#define WM_RELEASE(p)                                   \
    do {                                                \
        if (p) {                                        \
            ((IUnknown*)(p))->lpVtbl->Release((IUnknown*)(p)); \
            (p) = NULL;                                 \
        }                                               \
    } while (0)
