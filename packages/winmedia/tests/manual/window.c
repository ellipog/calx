/* Use the same unscaled synthetic surface as the screen tests. */
#include "../screen/window.c"

/* Only look at the pointer over this window and near its centre. Never move it. */
uint32_t pointer_in_box(uint64_t window) {
    HWND w = (HWND)(uintptr_t)window;
    CURSORINFO info = {.cbSize = sizeof(CURSORINFO)};
    if (!GetCursorInfo(&info) || info.flags != CURSOR_SHOWING || WindowFromPoint(info.ptScreenPos) != w) return 0;
    POINT p = info.ptScreenPos;
    if (!ScreenToClient(w, &p)) return 0;
    return p.x >= 304 && p.x < 336 && p.y >= 164 && p.y < 196;
}
