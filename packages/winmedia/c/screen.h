/* The two ways Windows gives a screen's frames, as capture.c keeps them. The adopting functions are
 * apart from those that ask Windows for a capture, so a test can put COM objects of its own under
 * them. */
#pragma once
#include "wm11.h"
#include <windows.graphics.capture.h>

/* A display as it is now, its size as it's seen. */
typedef struct Display {
    uint64_t output; /* its HMONITOR */
    int64_t adapter;
    int32_t left, top;
    uint32_t width, height, rotation, hdr;
    float white;
    uint32_t reserved;
} Display;

typedef struct FrameFacts {
    int64_t time;
    uint64_t output;
    uint32_t width, height, missed, changed, protected_, reserved;
} FrameFacts;

typedef __x_ABI_CWindows_CGraphics_CCapture_CIGraphicsCaptureItem CaptureItem;
typedef __x_ABI_CWindows_CGraphics_CCapture_CIDirect3D11CaptureFramePool CapturePool;
typedef __x_ABI_CWindows_CGraphics_CCapture_CIDirect3D11CaptureFrame CaptureFrame;
typedef __x_ABI_CWindows_CGraphics_CCapture_CIGraphicsCaptureSession CaptureSession;
typedef __x_ABI_CWindows_CGraphics_CDirectX_CDirect3D11_CIDirect3DDevice CaptureDevice;

/* What capture.c asks the system, in one place, so a test can have displays, windows and captures of
 * its own. All that's done with the answers is the same for both. */
typedef struct ScreenSystem {
    HRESULT(WINAPI* displays)(REFIID iid, void** out);              /* CreateDXGIFactory1 */
    HRESULT(WINAPI* factory)(HSTRING type, REFIID iid, void** out); /* RoGetActivationFactory */
    LONG(WINAPI* config_sizes)(UINT32 flags, UINT32* paths, UINT32* modes);
    LONG(WINAPI* config)(UINT32 flags, UINT32* paths, DISPLAYCONFIG_PATH_INFO* path, UINT32* modes,
                         DISPLAYCONFIG_MODE_INFO* mode, DISPLAYCONFIG_TOPOLOGY_ID* topology);
    LONG(WINAPI* config_info)(DISPLAYCONFIG_DEVICE_INFO_HEADER* what);
    BOOL(WINAPI* is_window)(HWND window);
    HMONITOR(WINAPI* monitor_of)(HWND window, DWORD otherwise);
    BOOL(WINAPI* affinity)(HWND window, DWORD* out);
} ScreenSystem;

/* Windows' own, unless a test puts its own there, which it does before it asks for anything. */
extern const ScreenSystem* wmc_system;

typedef struct Wgc Wgc; /* Windows Graphics Capture */
typedef struct Dup Dup; /* Desktop Duplication */

/* Takes over the caller's references to a pool and a session of `item`, and starts hearing from
 * them. */
int32_t wmc_graphics_adopt(Wgc* w, Dev11* d, CaptureItem* item, CapturePool* pool, CaptureSession* session);
/* The same for a duplication. */
int32_t wmc_dup_adopt(Dup* x, Dev11* d, IDXGIOutputDuplication* dup);
