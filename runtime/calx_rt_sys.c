/* Calx runtime OS/system helpers: std.env, std.time, std.term, std.process, std.thread sleep.
 * Split out of calx_rt.c so core runtime units compile in parallel. */
#ifndef _WIN32
#define _GNU_SOURCE /* sched_getaffinity */
#endif
#include "calx_rt_internal.h"

#include <stddef.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>

#ifdef _WIN32
#include <errno.h>
#if defined(__x86_64__) || defined(_M_X64)
#include "calx_win32_min.h"
#else
#define WIN32_LEAN_AND_MEAN
#include <windows.h>
#include <psapi.h>
#endif
#pragma comment(lib, "advapi32.lib")
extern unsigned cx_signal_console;
#else
#include <errno.h>
#include <fcntl.h>
#include <limits.h>
#include <pwd.h>
#include <sched.h>
#include <signal.h>
#include <sys/ioctl.h>
#include <sys/stat.h>
#ifdef __linux__
#include <sys/random.h>
#endif
#include <termios.h>
#include <unistd.h>
#if defined(CX_IOS)
#include <mach/mach.h>
#include <sys/sysctl.h>
#elif defined(__APPLE__)
#include <mach/mach.h>
#include <sys/sysctl.h>
#elif defined(__aarch64__)
#include <sys/auxv.h>
#endif
#endif

#include "calx_probe.h"

#ifdef _WIN32
void cx_console_hook(PHANDLER_ROUTINE handler, int on);
#endif
extern void cx_rt_flush_stdout_and_write(const void* p, size_t n);
extern void cx_rt_panic_text(const char* s);
extern int cx_in_parallel(void);
extern void cx_out_flush(void);
#ifdef _WIN32
extern cx_u64 cx_rt_counter_hz;
#define counter_hz cx_rt_counter_hz
#endif
#define panic_text cx_rt_panic_text

typedef struct {
    cx_u8* ptr;
    cx_usize len;
} arg_text;

static void* must_alloc(size_t n) {
    void* p = malloc(n ? n : 1);
    if (!p) {
        fputs("calx: out of memory reading the environment\n", stderr);
        exit(101);
    }
    return p;
}

#ifdef _WIN32
static arg_text wide_text(const wchar_t* w, int n) {
    int bytes = n ? WideCharToMultiByte(CP_UTF8, 0, w, n, NULL, 0, NULL, NULL) : 0;
    arg_text a;
    a.ptr = must_alloc((size_t)bytes);
    a.len = (cx_usize)(bytes ? WideCharToMultiByte(CP_UTF8, 0, w, n, (char*)a.ptr, bytes, NULL, NULL) : 0);
    return a;
}
#else
static arg_text byte_text(const char* text) {
    const cx_u8* s = (const cx_u8*)text;
    size_t n = strlen(text);
    cx_u8* out = must_alloc(n * 3);
    size_t len = 0;
    for (size_t at = 0; at < n;) {
        cx_u8 b = s[at];
        size_t w = b < 0x80 ? 1 : b >= 0xC2 && b <= 0xDF ? 2 : b >= 0xE0 && b <= 0xEF ? 3 : b >= 0xF0 && b <= 0xF4 ? 4 : 0;
        if (w && at + w <= n && cx_utf8_valid(s + at, w)) {
            memcpy(out + len, s + at, w);
            len += w;
            at += w;
        } else {
            memcpy(out + len, "\xEF\xBF\xBD", 3);
            len += 3;
            at++;
        }
    }
    return (arg_text){out, len};
}
#endif

/* Declared by std/env.calx: the system the program was built for, 1 for Windows, 2 for Linux, 3
   for macOS and 4 for iOS (CLX-408), and its processor, 1 for x86-64 and 2 for Arm64 (D612). */
cx_u32 cx_env_os(void) {
#if defined(_WIN32)
    return 1;
#elif defined(CX_IOS)
    return 4;
#elif defined(__APPLE__)
    return 3;
#else
    return 2;
#endif
}
cx_u32 cx_env_arch(void) {
#if defined(__aarch64__) || defined(_M_ARM64)
    return 2;
#elif defined(__arm__)
    return 4;
#else
    return 1;
#endif
}

#if defined(__aarch64__) || defined(_M_ARM64)
/* What the system says the processor has, in calx_rt.h's CX_ARM_ bits: on Linux the auxiliary
 * vector's HWCAP bits, on Windows IsProcessorFeaturePresent, whose crypto flag is AES, PMULL,
 * SHA-1 and SHA-256 together, on macOS everything, as every Apple Silicon processor has it all,
 * from the M1 on, and on iOS all but SHA-512, which came with the A13, so sysctl is asked for it
 * (CLX-408). 0 is not asked yet; the answer has bit 31 set so it never is 0. */
static cx_u32 arm_features;

cx_u32 cx_arm_features(void) {
    cx_u32 f = __atomic_load_n(&arm_features, __ATOMIC_RELAXED);
    if (f) return f & ~0x80000000u;
    f = 0x80000000u;
#if defined(CX_IOS)
    f |= CX_ARM_CRC32 | CX_ARM_AES | CX_ARM_SHA2;
    int sha512 = 0;
    size_t size = sizeof sha512;
    if (sysctlbyname("hw.optional.armv8_2_sha512", &sha512, &size, NULL, 0) == 0 && sha512) f |= CX_ARM_SHA512;
#elif defined(__APPLE__)
    f |= CX_ARM_CRC32 | CX_ARM_AES | CX_ARM_SHA2 | CX_ARM_SHA512;
#elif defined(_WIN32)
    if (IsProcessorFeaturePresent(31)) f |= CX_ARM_CRC32; /* PF_ARM_V8_CRC32_INSTRUCTIONS_AVAILABLE */
    if (IsProcessorFeaturePresent(30)) f |= CX_ARM_AES | CX_ARM_SHA2; /* PF_ARM_V8_CRYPTO_INSTRUCTIONS_AVAILABLE */
    if (IsProcessorFeaturePresent(65)) f |= CX_ARM_SHA512; /* PF_ARM_SHA512_INSTRUCTIONS_AVAILABLE */
#else
    unsigned long hw = getauxval(AT_HWCAP);
    if (hw & (1ul << 7)) f |= CX_ARM_CRC32;                          /* HWCAP_CRC32 */
    if ((hw & (1ul << 3)) && (hw & (1ul << 4))) f |= CX_ARM_AES;     /* HWCAP_AES, HWCAP_PMULL */
    if ((hw & (1ul << 5)) && (hw & (1ul << 6))) f |= CX_ARM_SHA2;    /* HWCAP_SHA1, HWCAP_SHA2 */
    if (hw & (1ul << 21)) f |= CX_ARM_SHA512;                        /* HWCAP_SHA512 */
#endif
    __atomic_store_n(&arm_features, f, __ATOMIC_RELAXED);
    return f & ~0x80000000u;
}
#endif

/* Declared by std/env.calx: the processor the system has, numbered as cx_env_arch's, which is
 * Arm64 for an x64 program that Windows on Arm or macOS's Rosetta translates (CLX-276). Windows
 * runs an x64 program there without WOW64, so IsWow64Process2 says "unknown" of the process, but
 * gives the machine's own; it's from Windows 10 1709, so it's looked up. */
cx_u32 cx_env_native_arch(void) {
#if defined(_WIN32) && !defined(__aarch64__) && !defined(_M_ARM64)
    typedef BOOL(WINAPI * wow64_fn)(HANDLE, USHORT*, USHORT*);
    HMODULE kernel = GetModuleHandleW(L"kernel32.dll");
    wow64_fn machines = kernel ? (wow64_fn)(void*)GetProcAddress(kernel, "IsWow64Process2") : NULL;
    USHORT process = 0, native = 0;
    if (machines && machines(GetCurrentProcess(), &process, &native) && native == 0xAA64) return 2; /* IMAGE_FILE_MACHINE_ARM64 */
#elif defined(__APPLE__) && defined(__x86_64__)
    int translated = 0;
    size_t size = sizeof translated;
    if (sysctlbyname("sysctl.proc_translated", &translated, &size, NULL, 0) == 0 && translated == 1) return 2;
#endif
    return cx_env_arch();
}

/* Declared by std/env.calx (CLX-402): 1 if the program runs with the system's full rights, which
 * is an effective user id of 0 on Linux and macOS, and on Windows a process token that's elevated,
 * as an Administrator's is once UAC has asked, or always where UAC is off, and SYSTEM's. */
cx_u32 cx_env_elevated(void) {
#ifdef _WIN32
    HANDLE token;
    if (!OpenProcessToken(GetCurrentProcess(), TOKEN_QUERY, &token)) return 0;
    TOKEN_ELEVATION elevation = {0};
    DWORD size = 0;
    BOOL ok = GetTokenInformation(token, TokenElevation, &elevation, sizeof elevation, &size);
    CloseHandle(token);
    return ok && elevation.TokenIsElevated ? 1 : 0;
#else
    return geteuid() == 0 ? 1 : 0;
#endif
}

/* Declared by std/env.calx: the effective user id, or -1 on Windows, which has none. */
cx_i64 cx_env_user_id(void) {
#ifdef _WIN32
    return -1;
#else
    return (cx_i64)geteuid();
#endif
}

/* Declared by std/env.calx: the name of the user the program runs as, as cx_env_get gives a
 * value: written to `out` if its UTF-8 fits in `cap` bytes, its length, or -1 if there's none.
 * Windows' is the account's name, without its domain, as GetUserNameW gives it; Linux's and
 * macOS's is the effective user id's entry in the user database, which a user id that has none,
 * such as one a container is started as, hasn't. Bytes that aren't UTF-8 become U+FFFD. */
cx_i64 cx_env_user_name(cx_u8* out, cx_usize cap) {
    arg_text name;
#ifdef _WIN32
    wchar_t w[257]; /* UNLEN + 1 */
    DWORD n = 257;
    if (!GetUserNameW(w, &n) || n <= 1) return -1;
    name = wide_text(w, (int)n - 1); /* n counts the terminator */
#else
    long guess = sysconf(_SC_GETPW_R_SIZE_MAX);
    size_t size = guess > 0 ? (size_t)guess : 1024;
    struct passwd entry;
    struct passwd* found = NULL;
    char* buf = NULL;
    for (;;) {
        buf = must_alloc(size);
        int err = getpwuid_r(geteuid(), &entry, buf, size, &found);
        if (err != ERANGE || size >= ((size_t)1 << 20)) break;
        free(buf);
        size *= 4;
    }
    if (!found || !found->pw_name || !*found->pw_name) {
        free(buf);
        return -1;
    }
    name = byte_text(found->pw_name);
    free(buf);
#endif
    if (name.len <= cap) memcpy(out, name.ptr, name.len);
    free(name.ptr);
    return (cx_i64)name.len;
}

/* Declared by std/env.calx. The value of the environment variable named by the `n` bytes of
 * UTF-8 at `name`, written to `out` if its UTF-8 fits in `cap` bytes: its length in bytes, which
 * is more than `cap` if it didn't fit, or -1 if it isn't set or the name can't be one. Windows
 * holds the environment as UTF-16, whose unpaired surrogates become U+FFFD; Linux holds bytes,
 * and each that doesn't start a valid UTF-8 sequence becomes U+FFFD, as in the arguments. */
cx_i64 cx_env_get(const cx_u8* name, cx_usize n, cx_u8* out, cx_usize cap) {
    if (n == 0 || n > 32767 || memchr(name, 0, n) || memchr(name, '=', n)) return -1;
#ifdef _WIN32
    int wn = MultiByteToWideChar(CP_UTF8, 0, (const char*)name, (int)n, NULL, 0);
    wchar_t* wname = must_alloc(((size_t)wn + 1) * sizeof(wchar_t));
    MultiByteToWideChar(CP_UTF8, 0, (const char*)name, (int)n, wname, wn);
    wname[wn] = 0;
    /* With no room, Windows gives the size the value needs with its terminator, 1 for an empty
     * value, and 0 for one that isn't set. Another thread can change it between the two calls. */
    wchar_t* value = NULL;
    DWORD len = 0;
    DWORD size = GetEnvironmentVariableW(wname, NULL, 0);
    while (size != 0) {
        free(value);
        value = must_alloc((size_t)size * sizeof(wchar_t));
        SetLastError(0);
        len = GetEnvironmentVariableW(wname, value, size);
        if (len == 0 && GetLastError() == ERROR_ENVVAR_NOT_FOUND) size = 0;
        else if (len < size) break;
        else size = len;
    }
    free(wname);
    if (size == 0) {
        free(value);
        return -1;
    }
    int bytes = len ? WideCharToMultiByte(CP_UTF8, 0, value, (int)len, NULL, 0, NULL, NULL) : 0;
    if (bytes > 0 && (cx_usize)bytes <= cap) WideCharToMultiByte(CP_UTF8, 0, value, (int)len, (char*)out, bytes, NULL, NULL);
    free(value);
    return bytes;
#else
    char* cname = must_alloc(n + 1);
    memcpy(cname, name, n);
    cname[n] = 0;
    const cx_u8* s = (const cx_u8*)getenv(cname);
    free(cname);
    if (!s) return -1;
    size_t len = 0;
    size_t sn = strlen((const char*)s);
    for (size_t at = 0; at < sn;) {
        cx_u8 b = s[at];
        size_t w = b < 0x80 ? 1 : b >= 0xC2 && b <= 0xDF ? 2 : b >= 0xE0 && b <= 0xEF ? 3 : b >= 0xF0 && b <= 0xF4 ? 4 : 0;
        if (w && at + w <= sn && cx_utf8_valid(s + at, w)) {
            if (len + w <= cap) memcpy(out + len, s + at, w);
            len += w;
            at += w;
        } else {
            if (len + 3 <= cap) memcpy(out + len, "\xEF\xBF\xBD", 3);
            len += 3;
            at++;
        }
    }
    return (cx_i64)len;
#endif
}

/* --- std.time ------------------------------------------------------------------------------ */


/* Declared by std/time.calx: nanoseconds on a clock that never goes backward. */
cx_u64 cx_clock_ns(void) {
#ifdef _WIN32
    LARGE_INTEGER now;
    QueryPerformanceCounter(&now);
    cx_u64 c = (cx_u64)now.QuadPart;
    return c / counter_hz * 1000000000u + c % counter_hz * 1000000000u / counter_hz;
#else
    struct timespec ts;
    clock_gettime(CLOCK_MONOTONIC, &ts);
    return (cx_u64)ts.tv_sec * 1000000000u + (cx_u64)ts.tv_nsec;
#endif
}

#ifdef _WIN32
/* `QueryThreadCycleTime`'s cycles per second, which Windows doesn't publish: 0 until the first
 * `cx_clock_thread_cpu_ns` measures it, then the same for every thread from then on, so two
 * readings on one thread always use one rate. 1 if it couldn't be measured. On x64 the cycles are
 * the processor's time-stamp counter's, which runs at one rate whatever speed the cores run at. */
static cx_u64 thread_cycle_hz;

/* Measures that rate on the calling thread against `QueryPerformanceCounter`: three spins of a
 * millisecond each, keeping the fastest, since time the thread is switched out for only slows a
 * spin's rate down. 0 if the cycles didn't move. */
static cx_u64 measure_thread_cycle_hz(void) {
    HANDLE self = GetCurrentThread();
    cx_u64 best = 0;
    for (int round = 0; round < 3; round++) {
        LARGE_INTEGER from, to;
        ULONG64 began = 0, ended = 0;
        QueryPerformanceCounter(&from);
        if (!QueryThreadCycleTime(self, &began)) return 0;
        do {
            QueryPerformanceCounter(&to);
        } while ((cx_u64)(to.QuadPart - from.QuadPart) <= counter_hz / 1000);
        if (!QueryThreadCycleTime(self, &ended)) return 0;
        QueryPerformanceCounter(&to);
        cx_u64 ticks = (cx_u64)(to.QuadPart - from.QuadPart);
        cx_u64 cycles = (cx_u64)(ended - began);
        cx_u64 hz = cycles / ticks * counter_hz + cycles % ticks * counter_hz / ticks;
        if (hz > best) best = hz;
    }
    return best;
}
#endif

/* Declared by std/time.calx: the CPU time the calling thread has used, in the kernel and out, in
 * nanoseconds. It stands still while the thread waits or is switched out. */
cx_u64 cx_clock_thread_cpu_ns(void) {
#ifdef _WIN32
    cx_u64 hz = __atomic_load_n(&thread_cycle_hz, __ATOMIC_ACQUIRE);
    if (hz == 0) {
        cx_u64 measured = measure_thread_cycle_hz();
        if (measured == 0) measured = 1;
        /* Two threads may measure at once: the first to finish sets the rate for both. */
        if (__atomic_compare_exchange_n(&thread_cycle_hz, &hz, measured, 0, __ATOMIC_ACQ_REL, __ATOMIC_ACQUIRE)) {
            hz = measured;
        }
    }
    ULONG64 cycles = 0;
    if (hz > 1 && QueryThreadCycleTime(GetCurrentThread(), &cycles)) {
        return (cx_u64)cycles / hz * 1000000000u + (cx_u64)cycles % hz * 1000000000u / hz;
    }
    /* Where the cycles can't be had, the thread's times, which only move at each tick of the
     * system's clock, about every 15.6 ms. */
    FILETIME made, ended, kernel, user;
    if (!GetThreadTimes(GetCurrentThread(), &made, &ended, &kernel, &user)) return 0;
    cx_u64 k = (cx_u64)kernel.dwHighDateTime << 32 | kernel.dwLowDateTime;
    cx_u64 u = (cx_u64)user.dwHighDateTime << 32 | user.dwLowDateTime;
    return (k + u) * 100;
#else
    struct timespec ts;
    if (clock_gettime(CLOCK_THREAD_CPUTIME_ID, &ts) != 0) return 0;
    return (cx_u64)ts.tv_sec * 1000000000u + (cx_u64)ts.tv_nsec;
#endif
}

/* Declared by std/time.calx: the wall clock, as Java's `System.currentTimeMillis`. */
cx_i64 cx_clock_unix_ms(void) {
#ifdef _WIN32
    FILETIME ft;
    GetSystemTimePreciseAsFileTime(&ft);
    ULARGE_INTEGER t;
    t.LowPart = ft.dwLowDateTime;
    t.HighPart = ft.dwHighDateTime;
    /* 100-nanosecond ticks since 1601, which is 11644473600 seconds before 1970. */
    return (cx_i64)(t.QuadPart / 10000u) - 11644473600000;
#else
    struct timespec ts;
    clock_gettime(CLOCK_REALTIME, &ts);
    return (cx_i64)ts.tv_sec * 1000 + ts.tv_nsec / 1000000;
#endif
}

/* Declared by std/time.calx: the seconds the local time zone is ahead of UTC at `unix_ms`, by
 * the system's rules, so summer time counts. 0 where the system can't say. */
cx_i32 cx_clock_local_offset(cx_i64 unix_ms) {
    cx_i64 secs = unix_ms / 1000 - (unix_ms % 1000 < 0);
    time_t t = (time_t)secs;
    struct tm local;
#ifdef _WIN32
    if (localtime_s(&local, &t) != 0) return 0;
    /* The local fields read as if they were UTC, less the moment itself. */
    __time64_t as_utc = _mkgmtime64(&local);
    if (as_utc == -1) return 0;
    return (cx_i32)(as_utc - (__time64_t)t);
#else
    if (!localtime_r(&t, &local)) return 0;
    return (cx_i32)local.tm_gmtoff;
#endif
}

/* Declared by std/time.calx. The local time zone's abbreviation at a moment, as the system's
 * time zone database names it, such as "CET" or "+03", written to `out` if it fits in `cap`
 * bytes: its length in bytes, more than `cap` if it didn't fit, or -1 if there's none. Windows
 * has none: it names zones only in full, such as "W. Europe Standard Time". */
cx_i64 cx_clock_zone_abbreviation(cx_i64 unix_ms, cx_u8* out, cx_usize cap) {
#ifdef _WIN32
    (void)unix_ms;
    (void)out;
    (void)cap;
    return -1;
#else
    cx_i64 secs = unix_ms / 1000 - (unix_ms % 1000 < 0);
    time_t t = (time_t)secs;
    struct tm local;
    if (!localtime_r(&t, &local) || !local.tm_zone || !local.tm_zone[0]) return -1;
    size_t len = strlen(local.tm_zone);
    if (len <= cap) memcpy(out, local.tm_zone, len);
    return (cx_i64)len;
#endif
}


/* --- std.term: the terminal ----------------------------------------------------------------
 * Declared by std/term.calx as C functions, not in calx_rt.h. A program that puts standard input
 * in raw mode, or draws on the terminal, has it put back however it ends: `term_end` runs from
 * `take_exit`, so as `main` returns, at a panic and at `exit`, and also at the signals that end a
 * program from outside on POSIX, and at the console's Ctrl+C, Ctrl+Break and close on Windows. */

/* What's written to standard output at the end, to undo what the program drew. It's in one of two
 * buffers, so a new text can go in the other while a signal's handler writes the one in use. */
#define TERM_TEXT 1024
static char term_text[2][TERM_TEXT];
static cx_usize term_text_len[2];
static int term_text_in_use;
static int term_text_lock;
static int term_raw_on; /* standard input is in raw mode */
static int term_armed;  /* the handlers that put the terminal back are set */
static int term_ended;
#ifdef _WIN32
static DWORD term_mode;
#else
static struct termios term_mode;
#endif

static void term_cooked(void) {
    if (!__atomic_exchange_n(&term_raw_on, 0, __ATOMIC_ACQ_REL)) return;
#ifdef _WIN32
    SetConsoleMode(GetStdHandle(STD_INPUT_HANDLE), term_mode);
#else
    tcsetattr(0, TCSANOW, &term_mode);
#endif
}

/* Writes the text and puts standard input back, once. `flush` writes what standard output has
 * waiting first, which a signal's handler can't, since it may have stopped a thread that holds the
 * buffer's lock. */
void cx_rt_term_end(int flush) {
    if (!__atomic_load_n(&term_armed, __ATOMIC_ACQUIRE)) return;
    if (__atomic_exchange_n(&term_ended, 1, __ATOMIC_ACQ_REL)) return;
    int which = __atomic_load_n(&term_text_in_use, __ATOMIC_ACQUIRE);
    cx_usize n = term_text_len[which];
    if (flush) {
        cx_rt_flush_stdout_and_write(term_text[which], n);
    } else if (n) {
#ifdef _WIN32
        DWORD done;
        WriteFile(GetStdHandle(STD_OUTPUT_HANDLE), term_text[which], (DWORD)n, &done, NULL);
#else
        ssize_t r = write(1, term_text[which], n);
        (void)r;
#endif
    }
    term_cooked();
}

#ifdef _WIN32
/* Runs on a thread of its own, while the others carry on, so it doesn't touch the output buffer.
 * Returning FALSE lets the next handler, in the end the system's, end the program. */
static BOOL WINAPI term_control(DWORD event) {
    /* An event std.signal handles is the program's, which goes on: its handler, the next, has
     * it, and the terminal is put back as the program ends. */
    if (event < 32 && (__atomic_load_n(&cx_signal_console, __ATOMIC_ACQUIRE) & (1u << event))) return FALSE;
    cx_rt_term_end(0);
    return FALSE;
}
#else
static const int term_signals[] = {SIGINT, SIGTERM, SIGHUP, SIGQUIT};

/* The handler is reset to the system's as it's entered, and the signal is blocked until it
 * returns, so raising it again ends the program as it would have. */
static void term_signal(int sig) {
    cx_rt_term_end(0);
    raise(sig);
}
#endif

static void term_arm(void) {
    if (__atomic_exchange_n(&term_armed, 1, __ATOMIC_ACQ_REL)) return;
#ifdef _WIN32
    cx_console_hook(term_control, 1);
#else
    /* Only where the program, or what started it, hasn't set its own. */
    for (size_t i = 0; i < sizeof term_signals / sizeof term_signals[0]; i++) {
        struct sigaction was;
        if (sigaction(term_signals[i], NULL, &was) != 0 || (was.sa_flags & SA_SIGINFO) || was.sa_handler != SIG_DFL) continue;
        struct sigaction a;
        memset(&a, 0, sizeof a);
        a.sa_handler = term_signal;
        a.sa_flags = SA_RESETHAND;
        sigemptyset(&a.sa_mask);
        sigaction(term_signals[i], &a, NULL);
    }
#endif
}

#ifdef CX_STATICLIB
/* The host's process as it was before `term_arm`, once the terminal has been put back, and ready for
 * the library's next run to arm it again. A handler that's no longer this one is the host's own. */
void cx_rt_term_disarm(void) {
    if (!__atomic_load_n(&term_armed, __ATOMIC_ACQUIRE)) return;
#ifdef _WIN32
    cx_console_hook(term_control, 0);
#else
    for (size_t i = 0; i < sizeof term_signals / sizeof term_signals[0]; i++) {
        struct sigaction now;
        if (sigaction(term_signals[i], NULL, &now) != 0 || (now.sa_flags & SA_SIGINFO) || now.sa_handler != term_signal) continue;
        signal(term_signals[i], SIG_DFL);
    }
#endif
    term_text_len[0] = term_text_len[1] = 0;
    __atomic_store_n(&term_ended, 0, __ATOMIC_RELEASE);
    __atomic_store_n(&term_armed, 0, __ATOMIC_RELEASE);
}
#endif

void cx_term_at_exit(const cx_u8* p, cx_usize n) {
    if (n > TERM_TEXT) n = TERM_TEXT;
    while (__atomic_exchange_n(&term_text_lock, 1, __ATOMIC_ACQUIRE)) {
#ifdef _WIN32
        SwitchToThread();
#else
        sched_yield();
#endif
    }
    int next = 1 - __atomic_load_n(&term_text_in_use, __ATOMIC_ACQUIRE);
    if (n) memcpy(term_text[next], p, n);
    term_text_len[next] = n;
    __atomic_store_n(&term_text_in_use, next, __ATOMIC_RELEASE);
    __atomic_store_n(&term_text_lock, 0, __ATOMIC_RELEASE);
    term_arm();
}

cx_u32 cx_term_raw(void) {
    if (__atomic_load_n(&term_raw_on, __ATOMIC_ACQUIRE)) return 1;
#ifdef _WIN32
#ifndef ENABLE_VIRTUAL_TERMINAL_INPUT
#define ENABLE_VIRTUAL_TERMINAL_INPUT 0x0200
#endif
    HANDLE h = GetStdHandle(STD_INPUT_HANDLE);
    DWORD mode;
    if (h == NULL || h == INVALID_HANDLE_VALUE || !GetConsoleMode(h, &mode)) return 0;
    term_mode = mode;
    /* Keys come as the VT sequences a terminal sends, such as ESC [ A for the up arrow. */
    DWORD off = ENABLE_LINE_INPUT | ENABLE_ECHO_INPUT | ENABLE_PROCESSED_INPUT | ENABLE_WINDOW_INPUT | ENABLE_MOUSE_INPUT;
    if (!SetConsoleMode(h, (mode & ~off) | ENABLE_VIRTUAL_TERMINAL_INPUT)) return 0;
#else
    struct termios t;
    if (!isatty(0) || tcgetattr(0, &t) != 0) return 0;
    term_mode = t;
    t.c_iflag &= ~(tcflag_t)(BRKINT | ICRNL | INLCR | IGNCR | ISTRIP | IXON | PARMRK);
    t.c_lflag &= ~(tcflag_t)(ICANON | ECHO | ECHONL | ISIG | IEXTEN);
    t.c_cc[VMIN] = 1;
    t.c_cc[VTIME] = 0;
    if (tcsetattr(0, TCSANOW, &t) != 0) return 0;
#endif
    term_arm();
    __atomic_store_n(&term_raw_on, 1, __ATOMIC_RELEASE);
    return 1;
}

void cx_term_cooked(void) { term_cooked(); }

/* The terminal's columns in the high 32 bits and rows in the low, or 0 if standard output isn't
 * one. On Windows it's the console's window, not its buffer, which can be taller. */
cx_u64 cx_term_size(void) {
    cx_u64 columns, rows;
#ifdef _WIN32
    CONSOLE_SCREEN_BUFFER_INFO i;
    if (!GetConsoleScreenBufferInfo(GetStdHandle(STD_OUTPUT_HANDLE), &i)) return 0;
    columns = (cx_u64)(i.srWindow.Right - i.srWindow.Left + 1);
    rows = (cx_u64)(i.srWindow.Bottom - i.srWindow.Top + 1);
#else
    struct winsize w;
    if (ioctl(1, TIOCGWINSZ, &w) != 0) return 0;
    columns = w.ws_col;
    rows = w.ws_row;
#endif
    if (!columns || !rows) return 0;
    return columns << 32 | rows;
}

/* The code point `c` as UTF-8 at `p`, which has room for 4 bytes. Returns how many it took. */
static cx_usize utf8_put(cx_u8* p, cx_u32 c) {
    if (c < 0x80) {
        p[0] = (cx_u8)c;
        return 1;
    }
    if (c < 0x800) {
        p[0] = (cx_u8)(0xC0 | (c >> 6));
        p[1] = (cx_u8)(0x80 | (c & 0x3F));
        return 2;
    }
    if (c < 0x10000) {
        p[0] = (cx_u8)(0xE0 | (c >> 12));
        p[1] = (cx_u8)(0x80 | ((c >> 6) & 0x3F));
        p[2] = (cx_u8)(0x80 | (c & 0x3F));
        return 3;
    }
    p[0] = (cx_u8)(0xF0 | (c >> 18));
    p[1] = (cx_u8)(0x80 | ((c >> 12) & 0x3F));
    p[2] = (cx_u8)(0x80 | ((c >> 6) & 0x3F));
    p[3] = (cx_u8)(0x80 | (c & 0x3F));
    return 4;
}

/* What's typed, as UTF-8. A Windows console's input is UTF-16, read with `ReadConsoleW`, since
 * reading it as bytes loses what isn't ASCII; a surrogate whose pair hasn't come waits for the
 * next read. Outside raw mode, a read that starts with Ctrl+Z is the end of the input, as
 * `ReadFile` makes it, which is what Java's `System.in` and C's `read` see. Elsewhere, and from a
 * pipe or a file, it's `cx_in_read`. `n` is at least 8. A console that has gone, as one whose
 * window was closed goes while the `Hangup` handler waits, is the end too, as a hung-up terminal
 * is in `cx_in_read`: Windows doesn't say how a read fails then, so each error that means the
 * console's handle or connection has gone counts. */
cx_usize cx_term_read(cx_u8* p, cx_usize n) {
#ifdef _WIN32
    HANDLE h = GetStdHandle(STD_INPUT_HANDLE);
    DWORD mode;
    if (cx_in_parallel() || h == NULL || h == INVALID_HANDLE_VALUE || !GetConsoleMode(h, &mode)) return cx_in_read(p, n);
    cx_out_flush();
    static wchar_t high;
    wchar_t units[256];
    /* A unit gives at most 6 bytes: U+FFFD for a waiting surrogate it doesn't pair, and itself. */
    DWORD want = (DWORD)(n / 6 < 256 ? n / 6 : 256);
    for (;;) {
        DWORD got = 0;
        if (!ReadConsoleW(h, units, want, &got, NULL)) {
            DWORD e = GetLastError();
            if (e == ERROR_INVALID_HANDLE || e == ERROR_BROKEN_PIPE || e == ERROR_PIPE_NOT_CONNECTED || e == ERROR_NO_DATA) return 0;
            cx_panic_begin("<stdin>");
            panic_text("can't read standard input");
            cx_panic_end();
        }
        if (got > 0 && units[0] == 0x1A && (mode & ENABLE_PROCESSED_INPUT)) return 0;
        cx_usize out = 0;
        for (DWORD i = 0; i < got; i++) {
            cx_u32 c = units[i];
            if (high) {
                if (c >= 0xDC00 && c <= 0xDFFF) {
                    c = 0x10000 + (((cx_u32)high - 0xD800) << 10) + (c - 0xDC00);
                    high = 0;
                    out += utf8_put(p + out, c);
                    continue;
                }
                high = 0;
                out += utf8_put(p + out, 0xFFFD);
            }
            if (c >= 0xD800 && c <= 0xDBFF) {
                high = (wchar_t)c;
                continue;
            }
            if (c >= 0xDC00 && c <= 0xDFFF) c = 0xFFFD;
            out += utf8_put(p + out, c);
        }
        if (out) return out;
    }
#else
    return cx_in_read(p, n);
#endif
}

/* --- std.process: this process ------------------------------------------------------------- */

/* The memory of this process that's in RAM: its working set on Windows, its resident set on Linux
 * and macOS. */
cx_u64 cx_process_memory(void) {
#ifdef _WIN32
    PROCESS_MEMORY_COUNTERS c;
    return K32GetProcessMemoryInfo(GetCurrentProcess(), &c, sizeof c) ? (cx_u64)c.WorkingSetSize : 0;
#elif defined(__APPLE__)
    mach_task_basic_info_data_t info;
    mach_msg_type_number_t count = MACH_TASK_BASIC_INFO_COUNT;
    if (task_info(mach_task_self(), MACH_TASK_BASIC_INFO, (task_info_t)&info, &count) != KERN_SUCCESS) return 0;
    return (cx_u64)info.resident_size;
#else
    FILE* f = fopen("/proc/self/statm", "r");
    if (!f) return 0;
    unsigned long long size, resident;
    int ok = fscanf(f, "%llu %llu", &size, &resident) == 2;
    fclose(f);
    long page = sysconf(_SC_PAGESIZE);
    return ok && page > 0 ? (cx_u64)resident * (cx_u64)page : 0;
#endif
}

#if !defined(_WIN32) && !defined(__APPLE__)
/* A cgroup's memory limit, or 0 if it has none: `max`, or no such file. */
static cx_u64 cgroup_limit(const char* path) {
    FILE* f = fopen(path, "r");
    if (!f) return 0;
    unsigned long long v;
    int ok = fscanf(f, "%llu", &v) == 1;
    fclose(f);
    return ok ? (cx_u64)v : 0;
}

#endif

/* The lower of two limits, where 0 is none. */
static cx_u64 lower(cx_u64 a, cx_u64 b) { return a && (!b || a < b) ? a : b; }

/* A process's cgroup, read from `self`, /proc/self/cgroup or a test's copy of it, into `group`,
 * which holds `CGROUP_PATH` bytes: with `controller` NULL, cgroup v2's, the line "0::/path", and
 * otherwise cgroup v1's for that controller, a line "N:a,controller,b:/path". "" where there's
 * none. */
#define CGROUP_PATH 512
static void cgroup_own(const char* self, const char* controller, char* group) {
    group[0] = 0;
    FILE* f = fopen(self, "r");
    if (!f) return;
    char line[CGROUP_PATH + 128];
    size_t want = controller ? strlen(controller) : 0;
    /* A line longer than `line` comes in pieces, and only the first starts a line. */
    for (int starts = 1; fgets(line, sizeof line, f);) {
        int first = starts;
        starts = strchr(line, '\n') != NULL || feof(f);
        if (!first) continue;
        char* names = strchr(line, ':');
        char* path = names ? strchr(names + 1, ':') : NULL;
        if (!path) continue;
        names++;
        int mine = 0;
        if (!controller) {
            mine = strncmp(line, "0::", 3) == 0;
        } else {
            for (char* at = names; at < path;) {
                size_t len = strcspn(at, ",:");
                if (len == want && strncmp(at, controller, want) == 0) mine = 1;
                at += len + 1;
            }
        }
        if (!mine) continue;
        /* A group too long to hold is none. */
        size_t len = strcspn(path + 1, "\r\n");
        if (starts && len < CGROUP_PATH) {
            memcpy(group, path + 1, len);
            group[len] = 0;
        }
        break;
    }
    fclose(f);
}

/* Makes `group` its parent, or gives 0 at the top. */
static int cgroup_parent(char* group) {
    char* slash = strrchr(group, '/');
    if (!slash || group[0] == 0 || strcmp(group, "/") == 0) return 0;
    if (slash == group) strcpy(group, "/");
    else *slash = 0;
    return 1;
}

/* The processors a cgroup's CPU quota comes to, rounded up, or 0 if it has none: v2's "max",
 * v1's -1, no such file, or one that doesn't say. v2 has the quota and the period in one file,
 * `cpu.max`, as "400000 100000", and `period` is NULL then; v1 has them in two. */
static cx_u64 cgroup_quota(const char* quota, const char* period) {
    FILE* f = fopen(quota, "r");
    if (!f) return 0;
    long long q = 0, p = 0;
    int got = fscanf(f, "%lld %lld", &q, &p);
    fclose(f);
    if (period) {
        f = fopen(period, "r");
        if (!f) return 0;
        got = got >= 1 && fscanf(f, "%lld", &p) == 1 ? 2 : 0;
        fclose(f);
    }
    if (got < 2 || q <= 0 || p <= 0) return 0;
    return (cx_u64)(q / p + (q % p != 0));
}

/* The processors the CPU quotas of a process's cgroup and those above it come to, rounded up,
 * the lowest of them, or 0 where none has one. `fs` is where the cgroups are, /sys/fs/cgroup,
 * and `self` the process's list of its groups, /proc/self/cgroup. In a container the group
 * listed may be outside what it sees, and the top of what it sees its own, so each group above
 * is read, up to the top, and those it can't see are no such file. */
static cx_u64 cgroup_cpus(const char* fs, const char* self) {
    char group[CGROUP_PATH], quota[CGROUP_PATH + 128], period[CGROUP_PATH + 128];
    cx_u64 cpus = 0;
    cgroup_own(self, NULL, group);
    do {
        snprintf(quota, sizeof quota, "%s%s/cpu.max", fs, strcmp(group, "/") == 0 ? "" : group);
        cpus = lower(cgroup_quota(quota, NULL), cpus);
    } while (cgroup_parent(group));
    /* cgroup v1, whose cpu controller is often mounted with cpuacct, with "cpu" a link to it. */
    cgroup_own(self, "cpu", group);
    do {
        const char* g = strcmp(group, "/") == 0 ? "" : group;
        snprintf(quota, sizeof quota, "%s/cpu%s/cpu.cfs_quota_us", fs, g);
        snprintf(period, sizeof period, "%s/cpu%s/cpu.cfs_period_us", fs, g);
        cpus = lower(cgroup_quota(quota, period), cpus);
    } while (cgroup_parent(group));
    return cpus;
}

/* For tests/std/process_cgroup.calx: `cgroup_cpus` of the files under a folder of the test's own,
 * as `fs`, and a list of groups, as `self`. 0 for a path too long. */
cx_u32 cx_process_cgroup_cpus(const cx_u8* fs, cx_usize fs_n, const cx_u8* self, cx_usize self_n) {
    char a[CGROUP_PATH], b[CGROUP_PATH];
    if (fs_n >= sizeof a || self_n >= sizeof b) return 0;
    memcpy(a, fs, fs_n);
    a[fs_n] = 0;
    memcpy(b, self, self_n);
    b[self_n] = 0;
    cx_u64 cpus = cgroup_cpus(a, b);
    return cpus > 0xffffffffu ? 0xffffffffu : (cx_u32)cpus;
}

/* The memory this process may use: the machine's RAM, or less where a limit says, a job object's
 * on Windows, or the cgroup's on Linux, as a container has, the lowest of its own and its
 * parents'. macOS has no such limit. 0 where it can't say. */
cx_u64 cx_process_memory_limit(void) {
#if defined(__APPLE__)
    uint64_t bytes = 0;
    size_t len = sizeof bytes;
    return sysctlbyname("hw.memsize", &bytes, &len, NULL, 0) == 0 ? (cx_u64)bytes : 0;
#elif defined(_WIN32)
    MEMORYSTATUSEX m;
    m.dwLength = sizeof m;
    cx_u64 limit = GlobalMemoryStatusEx(&m) ? (cx_u64)m.ullTotalPhys : 0;
    JOBOBJECT_EXTENDED_LIMIT_INFORMATION job;
    if (QueryInformationJobObject(NULL, JobObjectExtendedLimitInformation, &job, sizeof job, NULL)) {
        if ((job.BasicLimitInformation.LimitFlags & JOB_OBJECT_LIMIT_PROCESS_MEMORY) && job.ProcessMemoryLimit < limit) limit = job.ProcessMemoryLimit;
        if ((job.BasicLimitInformation.LimitFlags & JOB_OBJECT_LIMIT_JOB_MEMORY) && job.JobMemoryLimit < limit) limit = job.JobMemoryLimit;
    }
    return limit;
#else
    long pages = sysconf(_SC_PHYS_PAGES), page = sysconf(_SC_PAGESIZE);
    cx_u64 limit = pages > 0 && page > 0 ? (cx_u64)pages * (cx_u64)page : 0;
    char group[CGROUP_PATH];
    cgroup_own("/proc/self/cgroup", NULL, group);
    char path[CGROUP_PATH + 128];
    do {
        snprintf(path, sizeof path, "/sys/fs/cgroup%s/memory.max", strcmp(group, "/") == 0 ? "" : group);
        limit = lower(cgroup_limit(path), limit);
    } while (cgroup_parent(group));
    /* cgroup v1, which says "no limit" with a very large number. */
    return lower(cgroup_limit("/sys/fs/cgroup/memory/memory.limit_in_bytes"), limit);
#endif
}

/* The CPU time every thread of this process has used, in nanoseconds: in the kernel and out. */
cx_u64 cx_process_cpu_ns(void) {
#ifdef _WIN32
    FILETIME made, ended, kernel, user;
    if (!GetProcessTimes(GetCurrentProcess(), &made, &ended, &kernel, &user)) return 0;
    cx_u64 k = (cx_u64)kernel.dwHighDateTime << 32 | kernel.dwLowDateTime;
    cx_u64 u = (cx_u64)user.dwHighDateTime << 32 | user.dwLowDateTime;
    return (k + u) * 100;
#else
    struct timespec t;
    if (clock_gettime(CLOCK_PROCESS_CPUTIME_ID, &t) != 0) return 0;
    return (cx_u64)t.tv_sec * 1000000000u + (cx_u64)t.tv_nsec;
#endif
}

/* The processors this process may run on, as `parallel for` counts them: on Windows and Linux,
 * those its affinity allows. A Windows process pinned within its group has a mask of its own;
 * one that isn't may run in every group. On Linux, no more than its cgroup's CPU quota comes to,
 * rounded up, the lowest of its own and its parents': a container given 4 processors' time on a
 * machine with 32 may run on any of them, and is stopped for the rest of each period once its
 * threads have used that time, so a thread for each of the 32 would spend it in an eighth of the
 * period (CLX-657). It's read each time, so a quota changed while the program runs counts from
 * then on. */
cx_u32 cx_process_processors(void) {
#ifdef _WIN32
    DWORD_PTR mine, machine;
    long n = GetProcessAffinityMask(GetCurrentProcess(), &mine, &machine) && mine && mine != machine
                 ? (long)__builtin_popcountll((unsigned long long)mine)
                 : (long)GetActiveProcessorCount(ALL_PROCESSOR_GROUPS);
#elif defined(__APPLE__)
    long n = sysconf(_SC_NPROCESSORS_ONLN); /* macOS has no affinity masks */
#else
    cpu_set_t set;
    long n = sched_getaffinity(0, sizeof set, &set) == 0 ? CPU_COUNT(&set) : sysconf(_SC_NPROCESSORS_ONLN);
    cx_u64 quota = cgroup_cpus("/sys/fs/cgroup", "/proc/self/cgroup");
    if (quota && n > 0 && quota < (cx_u64)n) n = (long)quota;
#endif
    return n > 0 ? (cx_u32)n : 1;
}


/* --- std.thread: sleeping ------------------------------------------------------------------ */

#if defined(_WIN32) && !defined(CREATE_WAITABLE_TIMER_HIGH_RESOLUTION)
#define CREATE_WAITABLE_TIMER_HIGH_RESOLUTION 0x00000002
#endif

/* Wait at least `ns` nanoseconds. */
void cx_thread_sleep(cx_u64 ns) {
#ifdef _WIN32
    if (!ns) return;
    /* Private to this wait, including on host threads that outlive a library. Windows before
     * 10 1803 rejects the high-resolution flag. Fall back to Sleep on any timer failure. */
    HANDLE timer = CreateWaitableTimerExW(NULL, NULL, CREATE_WAITABLE_TIMER_HIGH_RESOLUTION,
                                         TIMER_MODIFY_STATE | SYNCHRONIZE);
    for (;;) {
        cx_u64 start = cx_clock_ns();
        if (timer) {
            /* Negative for a relative interval. Round up in 100 ns units without overflowing. */
            LARGE_INTEGER due;
            due.QuadPart = -(LONGLONG)(ns / 100 + (ns % 100 != 0));
            if (!SetWaitableTimer(timer, &due, 0, NULL, NULL, FALSE) ||
                WaitForSingleObject(timer, INFINITE) != WAIT_OBJECT_0) {
                CloseHandle(timer);
                timer = NULL;
            }
        }
        if (!timer) {
            cx_u64 ms = ns / 1000000 + (ns % 1000000 != 0);
            Sleep(ms > 0xFFFFFFF0u ? 0xFFFFFFF0u : (DWORD)ms);
        }
        /* A coarse clock tick can wake Sleep early. Only wait again for the remainder. */
        cx_u64 elapsed = cx_clock_ns() - start;
        if (elapsed >= ns) break;
        ns -= elapsed;
    }
    if (timer) CloseHandle(timer);
#else
    struct timespec left = { (time_t)(ns / 1000000000u), (long)(ns % 1000000000u) };
    while (nanosleep(&left, &left) != 0 && errno == EINTR) {
    }
#endif
}


#if defined(__linux__)
long cx_linux_random(void* to, size_t n) {
    ssize_t got = getrandom(to, n, 0);
    if (got >= 0 || errno != ENOSYS) return got;
    int fd = open("/dev/urandom", O_RDONLY | O_CLOEXEC);
    if (fd < 0) return -1;
    got = read(fd, to, n);
    int e = errno;
    close(fd);
    errno = got == 0 ? EIO : e;
    return got == 0 ? -1 : got;
}
#endif

#ifndef _WIN32
/* In a user namespace on Linux, as some containers are, every user the namespace has no number for
 * is given as the overflow uid, root too. That's 65534 unless the machine says otherwise, and a
 * program can itself be that user there. */
int cx_is_one_user(unsigned uid) {
#ifdef __linux__
    unsigned long overflow = 65534, first, outside, count;
    FILE* f = fopen("/proc/sys/kernel/overflowuid", "re");
    if (f) {
        if (fscanf(f, "%lu", &overflow) != 1) overflow = uid;
        fclose(f);
    }
    if (uid != overflow) return 1;
    /* With a number for every user, it's an ordinary one. */
    f = fopen("/proc/self/uid_map", "re");
    if (!f) return 0;
    int all = fscanf(f, "%lu %lu %lu", &first, &outside, &count) == 3 && first == 0 && outside == 0 && count == 4294967295ul;
    fclose(f);
    return all;
#else
    (void)uid;
    return 1;
#endif
}

/* The folder local sockets' names are in: in another user's, or one open to others, what listens may
 * be anyone's (CLX-1041). */
int cx_own_folder(const char* dir) {
    struct stat st;
    if (lstat(dir, &st) != 0) return errno;
    if (!S_ISDIR(st.st_mode) || st.st_uid != getuid() || (st.st_mode & 077) || !cx_is_one_user(st.st_uid)) return EACCES;
    return 0;
}
#endif
