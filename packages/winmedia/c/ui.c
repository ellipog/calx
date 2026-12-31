/* One window that's never shown, and what hangs on it: the loop that waits for its messages and for
 * handles together, the icon beside the clock with its notices, and hotkeys. ui.calx wraps it.
 *
 * The window procedure only notes what happened in a ring of fixed size, which wm_ui_wait hands out
 * one at a time, so no Calx runs inside a message. Every call that would show or register something
 * goes through shell_notify, shell_set_key and shell_clear_key. With a log, those write down what
 * they were given and nothing reaches the system. */
#include "win.h"
#include <objbase.h>
#include <shellapi.h>
#include <stdarg.h>

/* What wm_ui_wait hands out, as ui.calx names them. */
enum {
    UI_NOTHING,
    UI_HANDLE,
    UI_KEY,
    UI_CHOSEN,
    UI_MENU,
    UI_NOTICE_CHOSEN,
    UI_NOTICE_GONE,
    UI_CLOSE,
    UI_ENDING,
    UI_ASLEEP,
    UI_AWAKE,
    UI_SCREENS,
    UI_ICON_LOST
};

#define UI_EVENTS 64
#define UI_KEYS 32
/* How many numbers each hotkey has with Windows, which takes them from 1 to 0xbfff. */
#define UI_KEY_TURNS (0xbfff / (UI_KEYS * 2) * 2)
#define UI_ICON 1
/* The timer that asks a busy taskbar again, how long it rests, and how often it's tried. */
#define UI_RETRY 1
#define UI_RETRY_MS 2000
#define UI_RETRIES 10
#define UI_ICON_MESSAGE (WM_APP + 1)

/* What the shell was asked, in place of asking it. */
typedef struct ShellLog {
    volatile LONG refs;
    /* After `pass` more calls, `refuse` of them fail with `code`. */
    uint32_t pass, refuse, code;
    size_t used;
    char text[16384];
} ShellLog;

typedef struct UiEvent {
    int32_t kind;
    int32_t a, b;
} UiEvent;

typedef struct UiKey {
    uint32_t mods, key;
    /* Windows' number for the key, or 0 while it isn't set. Each time it's set it gets its next one,
     * so a press of any before that's still on its way is told apart. */
    int id;
    int turn; /* which of its numbers is next */
} UiKey;

typedef struct Ui {
    DWORD thread;
    HWND window;
    ATOM atom;
    HINSTANCE module;
    UINT taskbar;
    ShellLog* log;
    UiEvent events[UI_EVENTS];
    uint32_t first, count;
    int64_t lost;
    /* The last thing handed out was a message, so handles are looked at first now. */
    int handles_next;
    UiKey keys[UI_KEYS];
    NOTIFYICONDATAW icon;
    HICON image;
    /* The program wants an icon, and the taskbar has it. */
    int wanted, there;
    /* How often it's still asked, if it didn't take the first one, and whether the program is told when
     * that's over: it knows of no icon if it never had one. */
    int retries, tells;
} Ui;

/* The log. */

static void log_line(ShellLog* log, const wchar_t* format, ...) {
    wchar_t line[1025];
    va_list args;
    va_start(args, format);
    int n = wvsprintfW(line, format, args);
    va_end(args);
    size_t room = sizeof log->text - log->used;
    int bytes = WideCharToMultiByte(CP_UTF8, 0, line, n, log->text + log->used, (int)room, NULL, NULL);
    if (bytes <= 0 || (size_t)bytes >= room) return;
    log->used += (size_t)bytes;
    log->text[log->used++] = '\n';
}

static BOOL log_answer(ShellLog* log) {
    if (log->pass) {
        log->pass--;
        return TRUE;
    }
    if (!log->refuse) return TRUE;
    log->refuse--;
    SetLastError(log->code);
    return FALSE;
}

int32_t wm_log_new(void** out) {
    ShellLog* log = wm_alloc(sizeof *log);
    *out = log;
    if (!log) return E_OUTOFMEMORY;
    log->refs = 1;
    return S_OK;
}

void wm_log_drop(void* p) {
    ShellLog* log = p;
    if (InterlockedDecrement(&log->refs) == 0) wm_free(log);
}

void wm_log_refuse(void* p, uint32_t pass, uint32_t refuse, uint32_t code) {
    ShellLog* log = p;
    log->pass = pass;
    log->refuse = refuse;
    log->code = code;
}

/* Copies the log's lines out, up to `room` bytes, and empties it. */
size_t wm_log_take(void* p, uint8_t* out, size_t room) {
    ShellLog* log = p;
    size_t n = log->used < room ? log->used : room;
    CopyMemory(out, log->text, n);
    log->used = 0;
    return n;
}

/* The shell. */

static BOOL shell_notify(Ui* ui, DWORD what, NOTIFYICONDATAW* d) {
    SetLastError(0);
    if (!ui->log) return Shell_NotifyIconW(what, d);
    BOOL ok = log_answer(ui->log);
    const wchar_t* said = ok ? L"" : L", refused";
    if (what == NIM_DELETE) {
        log_line(ui->log, L"icon %u deleted%s", d->uID, said);
    } else if (what == NIM_SETVERSION) {
        log_line(ui->log, L"icon %u speaks version %u%s", d->uID, d->uVersion, said);
    } else if (d->uFlags & NIF_INFO) {
        log_line(ui->log, L"icon %u notice \"%s\" \"%s\" 0x%x%s", d->uID, d->szInfoTitle, d->szInfo, d->dwInfoFlags,
                 said);
    } else {
        log_line(ui->log, L"icon %u %s \"%s\" 0x%x message 0x%x%s%s", d->uID, what == NIM_ADD ? L"added" : L"changed",
                 d->szTip, d->uFlags, d->uCallbackMessage, d->hIcon ? L"" : L", no image", said);
    }
    return ok;
}

static BOOL shell_set_key(Ui* ui, int id, UINT mods, UINT key) {
    SetLastError(0);
    if (!ui->log) return RegisterHotKey(ui->window, id, mods, key);
    BOOL ok = log_answer(ui->log);
    log_line(ui->log, L"key %d set 0x%x 0x%x%s", id, mods, key, ok ? L"" : L", refused");
    return ok;
}

static BOOL shell_clear_key(Ui* ui, int id) {
    SetLastError(0);
    if (!ui->log) return UnregisterHotKey(ui->window, id);
    BOOL ok = log_answer(ui->log);
    log_line(ui->log, L"key %d cleared%s", id, ok ? L"" : L", refused");
    return ok;
}

/* The ring. */

static int must_be_told(int32_t kind) { return kind == UI_CLOSE || kind == UI_ENDING; }

/* With no room left what's new is lost, but for what a program must not miss, which takes the place
 * of the last one it can miss, if none of its kind is there yet. Where all are such, the session's end
 * takes the last one's. */
static void note(Ui* ui, int32_t kind, int32_t a, int32_t b) {
    if (ui->count == UI_EVENTS) {
        ui->lost++;
        if (!must_be_told(kind)) return;
        for (int i = 0; i < UI_EVENTS; i++)
            if (ui->events[i].kind == kind) return;
        uint32_t at = UI_EVENTS;
        while (at > 0 && must_be_told(ui->events[(ui->first + at - 1) % UI_EVENTS].kind)) at--;
        if (!at && kind != UI_ENDING) return;
        for (; at && at < UI_EVENTS; at++) ui->events[(ui->first + at - 1) % UI_EVENTS] = ui->events[(ui->first + at) % UI_EVENTS];
        ui->count--;
    }
    UiEvent e = {kind, a, b};
    ui->events[(ui->first + ui->count++) % UI_EVENTS] = e;
}

/* The numbers of hotkey `slot`: two of the first 64, then two of the next, and so on. */
static int key_id(int slot, int turn) { return slot * 2 + 1 + turn % 2 + turn / 2 * (UI_KEYS * 2); }
static int key_slot(int id) { return (id - 1) % (UI_KEYS * 2) / 2; }

/* The next thing that happened, but for presses of a key that has been changed or cleared since. */
static int next_event(Ui* ui, int64_t* out) {
    while (ui->count) {
        UiEvent e = ui->events[ui->first];
        ui->first = (ui->first + 1) % UI_EVENTS;
        ui->count--;
        if (e.kind == UI_KEY) {
            if (e.a < 1 || ui->keys[key_slot(e.a)].id != e.a) continue;
            e.a = key_slot(e.a);
        }
        out[0] = e.kind;
        out[1] = e.a;
        out[2] = e.b;
        return 1;
    }
    return 0;
}

/* The icon. */

static HRESULT add_icon(Ui* ui) {
    ui->icon.uFlags = NIF_MESSAGE | NIF_ICON | NIF_TIP | NIF_SHOWTIP;
    /* A busy taskbar may take the icon and answer too late, which counts as refusing it. Then it
     * can be changed. */
    if (!shell_notify(ui, NIM_ADD, &ui->icon) && !shell_notify(ui, NIM_MODIFY, &ui->icon)) return wm_last();
    ui->icon.uVersion = NOTIFYICON_VERSION_4;
    if (!shell_notify(ui, NIM_SETVERSION, &ui->icon)) {
        HRESULT hr = wm_last();
        shell_notify(ui, NIM_DELETE, &ui->icon);
        return hr;
    }
    ui->there = 1;
    return S_OK;
}

/* Adds the icon. A taskbar that comes later says so. One that's there and was too busy doesn't, so
 * it's asked again. */
static HRESULT want_icon(Ui* ui, int tells) {
    HRESULT hr = add_icon(ui);
    /* Another picture or tip while it's asked again doesn't make the loss go untold. */
    ui->tells = FAILED(hr) && (tells || ui->tells);
    if (SUCCEEDED(hr)) return hr;
    ui->retries = UI_RETRIES;
    /* With a log it's only asked again by a message of the test's. */
    if (!ui->log) SetTimer(ui->window, UI_RETRY, UI_RETRY_MS, NULL);
    return hr;
}

static void ask_again(Ui* ui) {
    HRESULT hr = S_OK;
    if (ui->wanted && !ui->there) hr = add_icon(ui);
    if (FAILED(hr) && --ui->retries > 0) return;
    KillTimer(ui->window, UI_RETRY);
    if (FAILED(hr) && ui->tells) note(ui, UI_ICON_LOST, hr, 0);
    ui->tells = 0;
}

/* A taskbar that was too busy to say so may have it after all. */
static HRESULT take_icon_away(Ui* ui) {
    HRESULT hr = S_OK;
    if (ui->wanted && !shell_notify(ui, NIM_DELETE, &ui->icon) && ui->there) hr = wm_last();
    ui->wanted = ui->there = ui->tells = 0;
    return hr;
}

static void drop_image(Ui* ui) {
    if (!ui->image) return;
    DestroyIcon(ui->image);
    wm_count(WM_HANDLES, -1);
    ui->image = NULL;
}

/* Copies text cut to `room` units, NUL included, and never through a pair of surrogates. */
static HRESULT put_text(wchar_t* to, size_t room, const uint8_t* text, size_t n) {
    wchar_t* wide = wm_wide(text, n);
    if (!wide) return E_INVALIDARG;
    size_t len = (size_t)lstrlenW(wide);
    if (len >= room) {
        len = room - 1;
        if (IS_HIGH_SURROGATE(wide[len - 1])) len--;
    }
    CopyMemory(to, wide, len * sizeof(wchar_t));
    to[len] = 0;
    wm_free(wide);
    return S_OK;
}

/* The window. */

static LRESULT icon_message(Ui* ui, WPARAM w, LPARAM l) {
    if (HIWORD(l) != UI_ICON) return 0;
    switch (LOWORD(l)) {
        case NIN_SELECT:
        case NIN_KEYSELECT: note(ui, UI_CHOSEN, 0, 0); break;
        case WM_CONTEXTMENU: note(ui, UI_MENU, (short)LOWORD(w), (short)HIWORD(w)); break;
        case NIN_BALLOONUSERCLICK: note(ui, UI_NOTICE_CHOSEN, 0, 0); break;
        case NIN_BALLOONHIDE:
        case NIN_BALLOONTIMEOUT: note(ui, UI_NOTICE_GONE, 0, 0); break;
    }
    return 0;
}

static LRESULT CALLBACK window_proc(HWND window, UINT message, WPARAM w, LPARAM l) {
    if (message == WM_NCCREATE) {
        SetWindowLongPtrW(window, GWLP_USERDATA, (LONG_PTR)((CREATESTRUCTW*)l)->lpCreateParams);
        return DefWindowProcW(window, message, w, l);
    }
    Ui* ui = (Ui*)GetWindowLongPtrW(window, GWLP_USERDATA);
    if (!ui) return DefWindowProcW(window, message, w, l);
    if (ui->taskbar && message == ui->taskbar) {
        /* The taskbar started again and has forgotten every icon. */
        ui->there = 0;
        if (ui->wanted) want_icon(ui, 1);
        return 0;
    }
    switch (message) {
        case WM_HOTKEY: note(ui, UI_KEY, (int32_t)w, 0); return 0;
        case UI_ICON_MESSAGE: return icon_message(ui, w, l);
        case WM_CLOSE: note(ui, UI_CLOSE, 0, 0); return 0;
        case WM_QUERYENDSESSION: return TRUE;
        case WM_ENDSESSION:
            if (w) note(ui, UI_ENDING, 0, 0);
            return 0;
        case WM_POWERBROADCAST:
            if (w == PBT_APMSUSPEND) note(ui, UI_ASLEEP, 0, 0);
            if (w == PBT_APMRESUMEAUTOMATIC) note(ui, UI_AWAKE, 0, 0);
            return TRUE;
        case WM_DISPLAYCHANGE: note(ui, UI_SCREENS, 0, 0); return 0;
        case WM_TIMER:
            if (w != UI_RETRY) break;
            ask_again(ui);
            return 0;
        case WM_NCDESTROY:
            SetWindowLongPtrW(window, GWLP_USERDATA, 0);
            ui->window = NULL;
            wm_count(WM_HANDLES, -1);
            if (ui->log) log_line(ui->log, L"window gone");
            break;
    }
    return DefWindowProcW(window, message, w, l);
}

/* Undoes everything, the last thing first. It works on what's half made too. */
static void end(Ui* ui) {
    for (int i = UI_KEYS - 1; i >= 0; i--) {
        if (ui->keys[i].id) shell_clear_key(ui, ui->keys[i].id);
    }
    take_icon_away(ui);
    drop_image(ui);
    if (ui->window) DestroyWindow(ui->window);
    if (ui->atom) UnregisterClassW((LPCWSTR)MAKEINTATOM(ui->atom), ui->module);
    if (ui->log) wm_log_drop(ui->log);
    wm_free(ui);
}

int32_t wm_ui_new(const uint8_t* name, size_t n, void* log, void** out) {
    *out = NULL;
    wchar_t* title = wm_wide(name, n);
    if (!title) return E_INVALIDARG;
    Ui* ui = wm_alloc(sizeof *ui);
    if (!ui) {
        wm_free(title);
        return E_OUTOFMEMORY;
    }
    ui->thread = GetCurrentThreadId();
    if (log) {
        ui->log = log;
        InterlockedIncrement(&ui->log->refs);
    }
    /* The module this code is in, which is a DLL's when a library has it. */
    GetModuleHandleExW(GET_MODULE_HANDLE_EX_FLAG_FROM_ADDRESS | GET_MODULE_HANDLE_EX_FLAG_UNCHANGED_REFCOUNT,
                       (LPCWSTR)(void*)window_proc, &ui->module);
    wchar_t name_of_class[64];
    static volatile LONG made;
    wsprintfW(name_of_class, L"winmedia.ui.%u.%d", ui->thread, InterlockedIncrement(&made));
    WNDCLASSEXW c = {0};
    c.cbSize = sizeof c;
    c.lpfnWndProc = window_proc;
    c.hInstance = ui->module;
    c.lpszClassName = name_of_class;
    HRESULT hr = S_OK;
    ui->atom = RegisterClassExW(&c);
    if (!ui->atom) hr = wm_last();
    if (SUCCEEDED(hr)) {
        /* Only a top-level window hears that the taskbar started again or the session ends. With a
         * log it's one for messages alone, which hears nothing of the system's. */
        ui->window = CreateWindowExW(WS_EX_TOOLWINDOW, (LPCWSTR)MAKEINTATOM(ui->atom), title, WS_OVERLAPPED, 0, 0, 0, 0,
                                     log ? HWND_MESSAGE : NULL, NULL, ui->module, ui);
        if (ui->window) {
            wm_count(WM_HANDLES, 1);
        } else {
            hr = wm_last();
        }
    }
    wm_free(title);
    if (FAILED(hr)) {
        end(ui);
        return hr;
    }
    ui->taskbar = RegisterWindowMessageW(L"TaskbarCreated");
    /* A program that runs as administrator hears the taskbar, which doesn't, only if it says so. */
    if (!log && ui->taskbar) ChangeWindowMessageFilterEx(ui->window, ui->taskbar, MSGFLT_ALLOW, NULL);
    ui->icon.cbSize = sizeof ui->icon;
    ui->icon.hWnd = ui->window;
    ui->icon.uID = UI_ICON;
    ui->icon.uCallbackMessage = UI_ICON_MESSAGE;
    *out = ui;
    return S_OK;
}

/* On another thread the window can't be destroyed, so it's left as it is, and counted. */
int32_t wm_ui_drop(void* p) {
    Ui* ui = p;
    if (ui->thread != GetCurrentThreadId()) {
        wm_count(WM_STRANDED, 1);
        return RPC_E_WRONG_THREAD;
    }
    end(ui);
    return S_OK;
}

int64_t wm_ui_lost(void* p) { return ((Ui*)p)->lost; }

/* Hands on messages until one of them says something. Only so many at once, so that a flood of
 * messages that say nothing doesn't keep the handles from being looked at. */
static int next_message(Ui* ui, int64_t* out) {
    for (int i = 0; i < 64; i++) {
        MSG m;
        if (next_event(ui, out)) return 1;
        if (!PeekMessageW(&m, NULL, 0, 0, PM_REMOVE)) break;
        if (m.message == WM_QUIT) {
            note(ui, UI_CLOSE, 0, 0);
            continue;
        }
        TranslateMessage(&m);
        DispatchMessageW(&m);
    }
    return next_event(ui, out);
}

/* Waits for a message that says something or for one of `n` handles, at most `ms` milliseconds or
 * for ever for 0xffffffff. `out` gets the kind and its two numbers. Messages and handles take turns
 * when there are both. */
int32_t wm_ui_wait(void* p, const uintptr_t* handles, size_t n, uint32_t ms, int64_t* out) {
    Ui* ui = p;
    out[0] = UI_NOTHING;
    out[1] = out[2] = 0;
    if (ui->thread != GetCurrentThreadId()) return RPC_E_WRONG_THREAD;
    if (n > MAXIMUM_WAIT_OBJECTS - 1) return E_INVALIDARG;
    ULONGLONG start = GetTickCount64();
    for (;;) {
        int handles_first = ui->handles_next;
        DWORD got = WAIT_TIMEOUT;
        if (!handles_first && next_message(ui, out)) {
            ui->handles_next = 1;
            return S_OK;
        }
        if (n) got = WaitForMultipleObjects((DWORD)n, (const HANDLE*)handles, FALSE, 0);
        if (got == WAIT_TIMEOUT && handles_first && next_message(ui, out)) {
            ui->handles_next = 1;
            return S_OK;
        }
        if (got == WAIT_TIMEOUT) {
            ULONGLONG past = GetTickCount64() - start;
            if (ms != INFINITE && past >= ms) return S_OK;
            got = MsgWaitForMultipleObjectsEx((DWORD)n, (const HANDLE*)handles, ms == INFINITE ? INFINITE : ms - (DWORD)past,
                                              QS_ALLINPUT, MWMO_INPUTAVAILABLE);
            if (got == WAIT_TIMEOUT || got == WAIT_OBJECT_0 + n) continue;
        }
        if (got == WAIT_FAILED) return wm_last();
        out[0] = UI_HANDLE;
        out[1] = got >= WAIT_ABANDONED_0 ? got - WAIT_ABANDONED_0 : got - WAIT_OBJECT_0;
        ui->handles_next = 0;
        return S_OK;
    }
}

/* Shows the icon, or changes the one that's there. `size` pixels square of blue, green, red and
 * alpha bytes, from the top, or 0 for the program's own icon. S_FALSE says that there's no taskbar
 * yet: the icon is added when it comes. */
int32_t wm_ui_icon(void* p, const uint8_t* pixels, int32_t size, const uint8_t* tip, size_t n) {
    Ui* ui = p;
    if (ui->thread != GetCurrentThreadId()) return RPC_E_WRONG_THREAD;
    wchar_t text[ARRAYSIZE(ui->icon.szTip)];
    HRESULT hr = put_text(text, ARRAYSIZE(text), tip, n);
    if (FAILED(hr)) return hr;
    HICON image = NULL;
    if (size > 0) {
        size_t row = ((size_t)size + 15) / 16 * 2;
        uint8_t* none = wm_alloc(row * (size_t)size);
        if (!none) return E_OUTOFMEMORY;
        ICONINFO info = {TRUE, 0, 0, CreateBitmap(size, size, 1, 1, none), CreateBitmap(size, size, 1, 32, pixels)};
        wm_free(none);
        if (info.hbmMask && info.hbmColor) image = CreateIconIndirect(&info);
        if (!image) hr = wm_last();
        if (info.hbmMask) DeleteObject(info.hbmMask);
        if (info.hbmColor) DeleteObject(info.hbmColor);
        if (FAILED(hr)) return hr;
    } else {
        wchar_t path[MAX_PATH];
        DWORD len = GetModuleFileNameW(NULL, path, MAX_PATH);
        if (len && len < MAX_PATH) ExtractIconExW(path, 0, NULL, &image, 1);
        /* A program without one gets a copy of the system's. */
        if (!image) image = CopyIcon(LoadIconW(NULL, (LPCWSTR)IDI_APPLICATION));
        if (!image) return wm_last();
    }
    wm_count(WM_HANDLES, 1);
    HICON before = ui->image;
    ui->image = image;
    ui->icon.hIcon = image;
    CopyMemory(ui->icon.szTip, text, sizeof text);
    if (ui->there) {
        ui->icon.uFlags = NIF_ICON | NIF_TIP | NIF_SHOWTIP;
        if (!shell_notify(ui, NIM_MODIFY, &ui->icon)) hr = wm_last();
    } else {
        ui->wanted = 1;
        if (FAILED(want_icon(ui, 0))) hr = S_FALSE;
    }
    if (before) {
        DestroyIcon(before);
        wm_count(WM_HANDLES, -1);
    }
    return hr;
}

int32_t wm_ui_icon_drop(void* p) {
    Ui* ui = p;
    if (ui->thread != GetCurrentThreadId()) return RPC_E_WRONG_THREAD;
    HRESULT hr = take_icon_away(ui);
    drop_image(ui);
    return hr;
}

/* Shows a notice from the icon, or takes it away for no text. */
int32_t wm_ui_notice(void* p, const uint8_t* title, size_t title_len, const uint8_t* text, size_t text_len, uint32_t flags) {
    Ui* ui = p;
    if (ui->thread != GetCurrentThreadId()) return RPC_E_WRONG_THREAD;
    if (!ui->there) return HRESULT_FROM_WIN32(ERROR_NOT_FOUND);
    NOTIFYICONDATAW d = ui->icon;
    HRESULT hr = put_text(d.szInfoTitle, ARRAYSIZE(d.szInfoTitle), title, title_len);
    if (SUCCEEDED(hr)) hr = put_text(d.szInfo, ARRAYSIZE(d.szInfo), text, text_len);
    if (FAILED(hr)) return hr;
    d.uFlags = NIF_INFO | NIF_SHOWTIP;
    d.dwInfoFlags = flags;
    return shell_notify(ui, NIM_MODIFY, &d) ? S_OK : wm_last();
}

/* Sets hotkey `slot`. If another program has the new keys, the ones it had go on working. */
int32_t wm_ui_key(void* p, uint32_t slot, uint32_t mods, uint32_t key) {
    Ui* ui = p;
    if (ui->thread != GetCurrentThreadId()) return RPC_E_WRONG_THREAD;
    if (slot >= UI_KEYS) return E_INVALIDARG;
    UiKey* k = &ui->keys[slot];
    if (k->id && k->mods == mods && k->key == key) return S_OK;
    int id = key_id((int)slot, k->turn);
    if (!shell_set_key(ui, id, mods | MOD_NOREPEAT, key)) return wm_last();
    if (k->id) shell_clear_key(ui, k->id);
    k->mods = mods;
    k->key = key;
    k->id = id;
    k->turn = (k->turn + 1) % UI_KEY_TURNS;
    return S_OK;
}

int32_t wm_ui_key_drop(void* p, uint32_t slot) {
    Ui* ui = p;
    if (ui->thread != GetCurrentThreadId()) return RPC_E_WRONG_THREAD;
    if (slot >= UI_KEYS) return E_INVALIDARG;
    UiKey* k = &ui->keys[slot];
    if (!k->id) return S_OK;
    HRESULT hr = shell_clear_key(ui, k->id) ? S_OK : wm_last();
    k->id = 0;
    return hr;
}

/* For a window with a log: the number Windows would give in the message of a key's press, and the
 * message that says the taskbar started again. */
int32_t wm_ui_key_id(void* p, uint32_t slot) { return slot < UI_KEYS ? ((Ui*)p)->keys[slot].id : 0; }
uint32_t wm_ui_taskbar(void* p) { return ((Ui*)p)->taskbar; }

/* Puts a message in the window's queue, as the system would. Only with a log. */
int32_t wm_ui_post(void* p, uint32_t message, uint64_t w, int64_t l) {
    Ui* ui = p;
    if (!ui->log) return E_ACCESSDENIED;
    return PostMessageW(ui->window, message, (WPARAM)w, (LPARAM)l) ? S_OK : wm_last();
}
