/* A window of the test's own for real.calx to capture: rectangles of one colour each, over
 * everything else, on the thread that made it. */
#include <windows.h>
#include <dwmapi.h>
#include <stdint.h>

static const wchar_t name[] = L"winmedia capture test";

typedef DPI_AWARENESS_CONTEXT(WINAPI* SetAwareness)(DPI_AWARENESS_CONTEXT);

/* Without this Windows would scale it, and no pixel would be as it was drawn. */
void window_unscaled(void) {
    SetAwareness set = (SetAwareness)(void*)GetProcAddress(GetModuleHandleW(L"user32.dll"), "SetThreadDpiAwarenessContext");
    if (set) set(DPI_AWARENESS_CONTEXT_PER_MONITOR_AWARE_V2);
}

/* Does what's asked of the window, which only its own thread can. */
void window_pump(void) {
    MSG m;
    while (PeekMessageW(&m, NULL, 0, 0, PM_REMOVE)) {
        TranslateMessage(&m);
        DispatchMessageW(&m);
    }
}

uint64_t window_new(int32_t x, int32_t y, int32_t width, int32_t height) {
    WNDCLASSW c = {.lpfnWndProc = DefWindowProcW,
                   .hInstance = GetModuleHandleW(NULL),
                   .lpszClassName = name,
                   .hbrBackground = (HBRUSH)GetStockObject(BLACK_BRUSH)};
    RegisterClassW(&c);
    HWND w = CreateWindowExW(WS_EX_TOPMOST, name, name, WS_POPUP, x, y, width, height, NULL, NULL, c.hInstance, NULL);
    if (w) ShowWindow(w, SW_SHOWNOACTIVATE);
    window_pump();
    return (uint64_t)(uintptr_t)w;
}

/* `rects` has left, top, right, bottom and the colour, as 0xbbggrr, of each. */
void window_draw(uint64_t window, const int32_t* rects, size_t n) {
    HWND w = (HWND)(uintptr_t)window;
    HDC dc = GetDC(w);
    for (size_t i = 0; i < n; i++, rects += 5) {
        RECT at = {rects[0], rects[1], rects[2], rects[3]};
        HBRUSH brush = CreateSolidBrush((COLORREF)rects[4]);
        FillRect(dc, &at, brush);
        DeleteObject(brush);
    }
    ReleaseDC(w, dc);
    GdiFlush();
    window_pump();
    /* Until it's on the display, and covers what was there. */
    DwmFlush();
    DwmFlush();
}

void window_size(uint64_t window, int32_t width, int32_t height) {
    SetWindowPos((HWND)(uintptr_t)window, NULL, 0, 0, width, height, SWP_NOMOVE | SWP_NOZORDER | SWP_NOACTIVATE);
    window_pump();
}

/* Has the system leave the window out of what's captured, or not any more. */
uint32_t window_hide_from_capture(uint64_t window, uint32_t on) {
    BOOL ok = SetWindowDisplayAffinity((HWND)(uintptr_t)window, on ? WDA_EXCLUDEFROMCAPTURE : WDA_NONE);
    window_pump();
    return ok != 0;
}

void window_close(uint64_t window) {
    DestroyWindow((HWND)(uintptr_t)window);
    window_pump();
}
