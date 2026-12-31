/* The Calx runtime's compiled part. The driver builds this once per target and build mode and
 * links it into every program. */
#ifndef _WIN32
#define _GNU_SOURCE /* sched_getaffinity */
#endif
#include "calx_rt_internal.h"

/* Shared internal symbol mapping between calx_rt.c and calx_rt_par.c */
#define to_stderr cx_rt_to_stderr
#define fmt_to cx_rt_fmt_to
#define par_buffered cx_rt_par_buffered
#define par_depth cx_rt_par_depth
#define plugin_poll_result cx_rt_plugin_poll_result
#define host_poll_position cx_rt_host_poll_position
#define host_interrupt_timing cx_rt_host_interrupt_timing
#define plugin_interrupt_timing cx_rt_plugin_interrupt_timing
#define fuel_given cx_rt_fuel_given
#define fuel_reserved cx_rt_fuel_reserved
#define fuel_ran_out cx_rt_fuel_ran_out
#define fuel_disarmed cx_rt_fuel_disarmed
#define fuel_saved cx_rt_fuel_saved
#define out_held cx_rt_out_held
#define panic_cap cx_rt_panic_cap
#define thread_name cx_rt_thread_name
#define par_service cx_rt_par_service
#define my_ctx cx_rt_my_ctx
#define rt_state cx_rt_rt_state
#define catch_ever cx_rt_catch_ever
#define hook_armed cx_rt_hook_armed
#define hook_rec cx_rt_hook_rec
#define panic_how cx_rt_panic_how
#define hook_claim cx_rt_hook_claim
#define hook_panic_end cx_rt_hook_panic_end
#define init_lock cx_rt_init_lock
#define lib_runs cx_rt_lib_runs
#define lib_stopped cx_rt_lib_stopped
#define lib_my_run cx_rt_lib_my_run
#define lib_ever_panicked cx_rt_lib_ever_panicked
#define lib_tell_threads cx_rt_lib_tell_threads
#define flush_out cx_rt_flush_out
#define poll_later cx_rt_poll_later
#define out_bytes cx_rt_out_bytes
#define err_bytes cx_rt_err_bytes
#define take_exit cx_rt_take_exit
#define overflow_panic cx_rt_overflow_panic
#define panic_text cx_rt_panic_text
#define refuse_call cx_rt_refuse_call
#define ctx_collect cx_rt_ctx_collect
#define ctx_lines cx_rt_ctx_lines
#define name_default cx_rt_name_default
#define cap_text cx_rt_cap_text
#define cap_clear_segs cx_rt_cap_clear_segs
#define cap_free cx_rt_cap_free
#define cap_add_frames cx_rt_cap_add_frames
#define cap_capture_trace cx_rt_cap_capture_trace
#define sym_emit cx_rt_sym_emit
#define cap_symbolize cx_rt_cap_symbolize
#define cap_start cx_rt_cap_start
#define cap_new cx_rt_cap_new
#define stack_end cx_rt_stack_end
#define end_now cx_rt_end_now
#define sym_out cx_rt_sym_out
#define par_write cx_rt_par_write
#define par_panicked cx_rt_par_panicked
#define lib_give_up cx_rt_lib_give_up
#define lib_forget_panic cx_rt_lib_forget_panic
#define lib_panic_begin cx_rt_lib_panic_begin
#define lib_finish cx_rt_lib_finish
#define lib_trace_begin cx_rt_lib_trace_begin
#define catch_takes cx_rt_catch_takes
#define catch_here cx_rt_catch_here
#define catch_fatal_end cx_rt_catch_fatal_end
#define catch_overflow cx_rt_catch_overflow
#define catch_return cx_rt_catch_return
#define catch_context cx_rt_catch_context


#include <stddef.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>
#if defined(__SSE2__)
#include <emmintrin.h>
#elif defined(__aarch64__) || defined(_M_ARM64)
#include <arm_neon.h>
#endif

#ifdef _WIN32
#include <errno.h>
#include <fcntl.h>
#include <io.h>
#include <malloc.h> /* _resetstkoflw */
#include <signal.h> /* SIGABRT, for std.panic's hook */
#if defined(__x86_64__) || defined(_M_X64)
#include "calx_win32_min.h"
#else
#define WIN32_LEAN_AND_MEAN
#include <windows.h>
#include <psapi.h> /* K32GetProcessMemoryInfo, which kernel32 has */
#endif
/* WaitOnAddress and WakeByAddressAll, for the workers of `parallel for`. */
#pragma comment(lib, "synchronization.lib")
/* OpenProcessToken, GetTokenInformation and GetUserNameW, for std.env's user. */
#pragma comment(lib, "advapi32.lib")
#else
#include <errno.h>
#include <fcntl.h>
#include <limits.h>
#include <pthread.h>
#include <pwd.h>
#include <sched.h>
#include <setjmp.h>
#include <signal.h>
#include <sys/ioctl.h>
#include <sys/mman.h>
#include <sys/stat.h>
#include <sys/ucontext.h>
#include <termios.h>
#include <unistd.h>
#if defined(CX_IOS)
#include <mach/mach.h>
#include <os/os_sync_wait_on_address.h>
#include <sys/sysctl.h>
/* On iOS, the public wait and wake on an address, from iOS 17.4, which the oldest iOS a build is
 * for has: __ulock_wait is private, and an app that calls a private function is turned away from
 * the App Store (CLX-408). */
#elif defined(__APPLE__)
#include <mach/mach.h>
#include <sys/sysctl.h>
/* The wait and wake on an address that libc++'s atomic waits and Rust's std use, which every
 * macOS since 10.12 has; os_sync_wait_on_address is the same from 14.4 (CLX-277). */
extern int __ulock_wait(uint32_t operation, void* addr, uint64_t value, uint32_t timeout_us);
extern int __ulock_wake(uint32_t operation, void* addr, uint64_t wake_value);
#define CX_UL_COMPARE_AND_WAIT 1u
#define CX_ULF_WAKE_ALL 0x100u
#else
#include <linux/futex.h>
#include <sys/prctl.h>
#include <sys/syscall.h>
#if defined(__aarch64__) || !defined(__GLIBC__)
#include <sys/auxv.h>
#endif
#ifndef __GLIBC__
#include <sys/resource.h>
#endif
#endif
#endif
#include "calx_probe.h"

#ifdef CX_PROBE
/* --- std.probe ---------------------------------------------------------------------------- */

_Thread_local cx_u64 cx_probe_counts[CX_PROBE_COUNTS];
void cx_probe_read(cx_u64* out) { memcpy(out, cx_probe_counts, sizeof cx_probe_counts); }
#endif

/* --- output ------------------------------------------------------------------------------- */

/* Standard output's buffer belongs to the main thread, and to the threads `Thread.spawn` starts
 * (D121), which take a lock once there are any. Inside a `parallel for`, every thread writes to
 * the buffer of the chunk it's running instead (see "parallel for" below). */
static unsigned char out_buf[1 << 16];
static size_t out_len;
static size_t out_room = sizeof out_buf; /* how much of it's used: nothing, for a test that can be ended */
_Thread_local int to_stderr; /* while `eprint` or a panic message is being written */
_Thread_local cx_String* fmt_to; /* while a string is being interpolated */

_Thread_local int par_buffered; /* output goes to the running chunk's buffer */
_Thread_local int par_depth;    /* inside a `parallel for`, even one run on this thread alone */
void par_write(int stream, const void* p, size_t n);

#ifdef _WIN32
#if _WIN32_WINNT < 0x0602
/* The plugin stack check uses this on every Windows target. MinGW's default
 * Windows 7 headers omit the declaration introduced in Windows 8. */
WINBASEAPI VOID WINAPI GetCurrentThreadStackLimits(PULONG_PTR low, PULONG_PTR high);
#endif
#if defined(_M_ARM64) || defined(__aarch64__)
/* Windows on Arm unwinds each frame from its function's table entry, found by address. A call to
 * a function that never returns, such as a panic's, can be a function's last instruction, so its
 * return address is past the function's end, in the next one, whose entry unwinds the frame
 * wrongly and ends the walk (CLX-276): RtlCaptureStackBackTrace gave a panic no Calx frames. So
 * each caller's entry is found at its call, 4 bytes before where it returns to, as debuggers find
 * it. A function with no entry is a leaf, which returns through LR. */
__attribute__((noinline)) int cx_stack_capture(void** frames, int max, int skip) {
    CONTEXT c;
    RtlCaptureContext(&c);
    ULONG_PTR low = 0, high = 0;
    GetCurrentThreadStackLimits(&low, &high);
    int n = 0;
    for (int depth = 0; depth < 4096 && c.Pc; depth++) {
        DWORD64 pc = c.Pc, sp = c.Sp;
        if (depth > 0) {  /* depth 0 is this function's own */
            if (skip > 0) {
                skip--;
            } else if (n < max) {
                frames[n++] = (void*)(uintptr_t)pc;
            } else {
                break;
            }
        }
        DWORD64 at = depth > 0 ? pc - 4 : pc;
        DWORD64 base = 0;
        PRUNTIME_FUNCTION fn = RtlLookupFunctionEntry(at, &base, NULL);
        if (fn) {
            void* data;
            DWORD64 frame;
            RtlVirtualUnwind(UNW_FLAG_NHANDLER, base, at, fn, &c, &data, &frame, NULL);
        } else {
            c.Pc = c.Lr;
            c.Lr = 0;
        }
        /* A stack only grows down, so each caller's frame is above the last, within the stack. */
        if (c.Sp < sp || c.Sp < low || c.Sp >= high || (c.Pc == pc && c.Sp == sp)) break;
    }
    return n;
}
#else
/* Not inlined or tail-called, so the frame it skips is its own. */
__attribute__((noinline, disable_tail_calls)) int cx_stack_capture(void** frames, int max, int skip) {
    USHORT n = RtlCaptureStackBackTrace((ULONG)skip + 1, (ULONG)max, frames, NULL);
    return (int)n;
}
#endif
#endif

static int out_shared; /* a thread has been spawned, so writing takes the lock */
#ifdef _WIN32
static SRWLOCK out_mutex = SRWLOCK_INIT;
#else
static pthread_mutex_t out_mutex = PTHREAD_MUTEX_INITIALIZER;
#endif

/* The runtime's locks this thread holds (see "catching panics" below). */
_Thread_local int cx_crit_depth;
/* The plugin heap this thread's allocations take from, or null, and whether a block is in it
 * (calx_alloc.c, CLX-74). */
extern CX_THREAD_LOCAL void* cx_ph_cur;
#ifdef CX_PLUGIN
extern CX_THREAD_LOCAL cx_u64 cx_ph_owner;
void cx_ph_abandon(void* before);
void cx_ph_reclaim(cx_u64 owner);
#endif
int cx_ph_mine(const void* p);
int cx_ph_enter(cx_u64 heap);
void cx_ph_leave(cx_u64 heap, int reset);
void cx_ph_range(cx_usize* lo, cx_usize* span, cx_usize* limit);
void* cx_ph_lend(cx_usize n);
void* cx_ph_relend(void* p, cx_usize old, cx_usize n, cx_usize keep);
/* Tick budgets (CLX-6): the ticks this thread has left, which code built with `--fuel` counts
 * down, CX_FUEL_NONE when it has no budget; the budget it was given, for the panic's message, or
 * -1; and whether it has just run out, for the catch it goes to (see "catching panics" below). */
_Thread_local cx_i64 cx_fuel = CX_FUEL_NONE;
/* An interrupting plugin's looks at its host's flag (CX_PLUGIN_TICK): the fuel at which the next is
 * due, how many the bound call has made, and in a replay, the one to stop at. */
_Thread_local cx_i64 cx_plugin_poll_at;
_Thread_local const cx_u32* cx_plugin_interrupt;
_Thread_local cx_u64 cx_plugin_poll_count;
_Thread_local cx_u64 cx_plugin_poll_target;
_Thread_local cx_u64* plugin_poll_result;
_Thread_local cx_u64* host_poll_position;
_Thread_local cx_u64* host_interrupt_timing;
#ifdef CX_PLUGIN
_Thread_local cx_u64* plugin_interrupt_timing;
#endif
_Thread_local cx_i64 fuel_given = -1;
#ifdef CX_PLUGIN
/* Ticks withheld by tighter plugin-local calls, relative to the bound export. */
_Thread_local cx_i64 fuel_reserved;
#endif
_Thread_local int fuel_ran_out;
_Thread_local int fuel_disarmed;
_Thread_local cx_i64 fuel_saved;
/* This thread holds `out_mutex`, so a panic that ends the program can't write standard output. */
_Thread_local int out_held;

/* Read once, so a lock and its unlock agree. */
static int out_lock(void) {
    int shared = __atomic_load_n(&out_shared, __ATOMIC_ACQUIRE);
    if (!shared) return 0;
#ifdef _WIN32
    AcquireSRWLockExclusive(&out_mutex);
#else
    pthread_mutex_lock(&out_mutex);
#endif
    out_held = 1;
    CX_CRIT_ENTER();
    return shared;
}

static void out_unlock(int shared) {
    if (!shared) return;
    CX_CRIT_LEAVE();
    out_held = 0;
#ifdef _WIN32
    ReleaseSRWLockExclusive(&out_mutex);
#else
    pthread_mutex_unlock(&out_mutex);
#endif
}

/* Set once a write to standard output has failed because its reader has gone, as a pipe's has
 * once `head` has read its lines and ended. What's written from then on is dropped, without
 * trying, so a program that goes on printing goes on cheaply (CLX-433). SIGPIPE is ignored from
 * the start (see `cx_start`), so the write fails with EPIPE rather than ending the program. */
static int out_gone;

/* Whether the write that just failed failed because the reader has gone. On Windows that's a pipe
 * whose read end was closed, ERROR_NO_DATA, or ERROR_BROKEN_PIPE, which the C library needn't give
 * as EPIPE, so its own code for the system's error is looked at too. */
static int out_reader_gone(void) {
#ifdef _WIN32
    unsigned long e = _doserrno;
    return errno == EPIPE || e == ERROR_NO_DATA || e == ERROR_BROKEN_PIPE;
#else
    return errno == EPIPE;
#endif
}

/* Writes the bytes to standard output through C's buffer, and with `flush` flushes that: 0, -1
 * once the reader has gone, or the C library's errno for any other failure. */
static int out_put(const void* p, size_t n, int flush) {
    if (__atomic_load_n(&out_gone, __ATOMIC_RELAXED)) return -1;
    errno = 0;
#ifdef _WIN32
    _doserrno = 0;
#endif
    if ((n == 0 || fwrite(p, 1, n, stdout) == n) && (!flush || fflush(stdout) == 0)) return 0;
    int e = errno ? errno : EIO;
    if (out_reader_gone()) {
        __atomic_store_n(&out_gone, 1, __ATOMIC_RELAXED);
        e = -1;
    }
    clearerr(stdout);
    return e;
}

/* 0, -1 once the reader has gone, or errno, as `out_put` gives. */
static int flush_locked(void) {
    int e = 0;
    if (out_len) {
        e = out_put(out_buf, out_len, 0);
        out_len = 0;
    }
    int f = out_put(NULL, 0, 1);
    return e ? e : f;
}

int flush_out(void) {
    int l = out_lock();
    int e = flush_locked();
    out_unlock(l);
    return e;
}

/* As the program ends at the panic hook's deadline, or a library that started itself is unloaded
 * or its process exits (CLX-736): what standard output has waiting is written, unless a thread
 * that has stopped holds its lock. With `keep` the lock is kept, since nothing more is to be
 * written. */
static void flush_out_if_free(int keep) {
    int shared = __atomic_load_n(&out_shared, __ATOMIC_ACQUIRE);
    for (int i = 0; i < 50; i++) {
#ifdef _WIN32
        if (!shared || TryAcquireSRWLockExclusive(&out_mutex)) {
            flush_locked();
            if (shared && !keep) ReleaseSRWLockExclusive(&out_mutex);
            return;
        }
        Sleep(1);
#else
        if (!shared || pthread_mutex_trylock(&out_mutex) == 0) {
            flush_locked();
            if (shared && !keep) pthread_mutex_unlock(&out_mutex);
            return;
        }
        struct timespec t = {0, 1000000L};
        nanosleep(&t, NULL);
#endif
    }
}

void out_bytes(const void* p, size_t n) {
    if (n == 0) return; /* an empty string's pointer can be null, which memcpy can't take */
    if (__atomic_load_n(&out_gone, __ATOMIC_RELAXED)) return;
    int l = out_lock();
    if (n > out_room - out_len) {
        flush_locked();
        if (n > out_room) {
            /* Flushed, since the end of it would stay in C's buffer, where nothing that asks whether
             * output waits (`out_len`) sees it: not a program that goes on to read its input. */
            out_put(p, n, 1);
            out_unlock(l);
            return;
        }
    }
    memcpy(out_buf + out_len, p, n);
    out_len += n;
    out_unlock(l);
}

/* Standard error, after whatever standard output has waiting. */
void err_bytes(const void* p, size_t n) {
    int l = out_lock();
    fwrite(p, 1, n, stderr);
    out_unlock(l);
}

/* A panic's text as it's written, kept for a static library's host, or for a program's panic hook
 * (see "std.panic" and "panics in a static library" below). */
_Thread_local panic_capture* panic_cap;
/* Keeps the bytes, and gives whether they're only kept: what a static library's panic says is the
 * host's, and what one `isolate` catches is its error, so neither is written. */
static int cap_write(const void* p, size_t n);

static void write_bytes(const void* p, size_t n) {
    if (n == 0) return;
    if (panic_cap && cap_write(p, n)) return;
    if (fmt_to) {
        cx_string_push_bytes(fmt_to, (const cx_u8*)p, n);
    } else if (par_buffered) {
        par_write(to_stderr, p, n);
    } else if (to_stderr) {
        err_bytes(p, n);
    } else {
        out_bytes(p, n);
    }
}

/* --- the end of the program ---------------------------------------------------------------
 * With threads, two could end the program at once: one returning from `main` and one
 * panicking, or two panicking. The first to get here does, and any other waits for it to. */

static int exit_taken;
static _Thread_local int exit_mine;

static __attribute__((noreturn)) void park(void) {
    for (;;) {
#ifdef _WIN32
        Sleep(INFINITE);
#else
        pause();
#endif
    }
}

void cx_rt_term_end(int flush);

/* Set by calx_proc.c once the program has started another, and called as the program ends, with
 * whether it's ending as it means to: by returning from `main` or calling `exit`. When it isn't,
 * as after a panic, the programs it started end with it. */
void (*cx_children_at_exit)(int normal);

/* Set by calx_signal.c once the program runs as a Windows service, and called as the program
 * ends, with whether it means to and the status `exit` gave, to tell the Service Control Manager
 * it has stopped. */
void (*cx_signal_at_exit)(int normal, int code);
static int exit_status;

void cx_exit_status(int code) { exit_status = code; }

/* The terminal is put back as the program found it first (see "std.term" below), so what the
 * program writes as it ends, such as a panic's message, shows as it would have. `normal` says
 * whether it's ending as it means to. */
/* std.panic's hook (see "std.panic" below): set once a program has one, and once a panic has gone
 * to it, and whether this is the thread it runs on. */
static int hook_fired;
#ifndef CX_STATICLIB
int hook_armed;
#endif
static _Thread_local int hook_thread;

/* The thread's name, which a panic gives the hook: "main", "thread 3" for the third `Thread.spawn`
 * started, "worker 2" for a `parallel for`'s, or what std.thread's `set_name` gave it. Empty on a
 * thread C started. */
_Thread_local char thread_name[NAME_CAP];

static void take_exit_as(int normal) {
    if (exit_mine) return;
    /* Once a panic has gone to the program's hook, the program ends as it ends after a panic, and
     * only from the hook's thread: another that returns from `main` or calls `exit` waits for it. */
    if (__atomic_load_n(&hook_fired, __ATOMIC_ACQUIRE)) {
        if (!hook_thread) park();
        normal = 0;
    }
    if (__atomic_exchange_n(&exit_taken, 1, __ATOMIC_ACQ_REL)) park();
    exit_mine = 1;
    void (*children)(int) = __atomic_load_n(&cx_children_at_exit, __ATOMIC_ACQUIRE);
    if (children) children(normal);
    cx_rt_term_end(1);
    void (*service)(int, int) = __atomic_load_n(&cx_signal_at_exit, __ATOMIC_ACQUIRE);
    if (service) service(normal, exit_status);
}

void take_exit(void) { take_exit_as(0); }

/* --- std.signal: what a signal wakes -------------------------------------------------------
 * The polls std.net's `wake_on_signal` was asked for, each woken by calx_signal.c as a signal the
 * program handles arrives. They're here, in the part of the runtime every program has, so
 * calx_net.c and calx_signal.c each work without the other. A `Net` lasts until the program ends,
 * so the list only grows. */
#define SIGNAL_WAKES 64
CX_COLD void cx_panic_text(const char* at, const char* message);
static struct {
    void (*wake)(cx_u64);
    cx_u64 arg;
} signal_wakes[SIGNAL_WAKES];
static int signal_wakes_count;
/* Held while one is added: two threads that each asked for their `Net` at once both took the same
 * place in the list, and one `Net` was never woken (CLX-386). Waking takes no lock, since a
 * signal's thread mustn't wait on one the program holds. */
static int signal_wakes_lock;

void cx_signal_wakes_add(void (*wake)(cx_u64), cx_u64 arg) {
    while (__atomic_exchange_n(&signal_wakes_lock, 1, __ATOMIC_ACQUIRE)) CX_SPIN_PAUSE();
    int n = __atomic_load_n(&signal_wakes_count, __ATOMIC_RELAXED);
    for (int i = 0; i < n; i++) {
        if (signal_wakes[i].arg == arg) {
            __atomic_store_n(&signal_wakes_lock, 0, __ATOMIC_RELEASE);
            return;
        }
    }
    if (n == SIGNAL_WAKES) {
        __atomic_store_n(&signal_wakes_lock, 0, __ATOMIC_RELEASE);
        cx_panic_text("std.net", "more than 64 polls are woken by signals");
    }
    signal_wakes[n].wake = wake;
    signal_wakes[n].arg = arg;
    /* Each is whole before the count says it's there, for the thread that wakes them. */
    __atomic_store_n(&signal_wakes_count, n + 1, __ATOMIC_RELEASE);
    __atomic_store_n(&signal_wakes_lock, 0, __ATOMIC_RELEASE);
}

void cx_signal_wakes_fire(void) {
    int n = __atomic_load_n(&signal_wakes_count, __ATOMIC_ACQUIRE);
    for (int i = 0; i < n; i++) signal_wakes[i].wake(signal_wakes[i].arg);
}

#ifdef _WIN32
/* A bit for each console event std.signal handles, `1 << CTRL_C_EVENT` and so on, which
 * std.term's handler leaves to it. */
unsigned cx_signal_console;

/* As the system's own handler ends a program at a console event it doesn't handle, for
 * std.signal's `raise`: with STATUS_CONTROL_C_EXIT, after the terminal is put back and what was
 * printed is written. */
void cx_signal_exit(void) {
    take_exit();
    flush_out();
    fflush(stderr);
    cx_looks_end();
    ExitProcess(0xC000013A);
}
#endif

/* The threads `Thread.spawn` started that are still running, which own memory the leak check
 * would count, and whether this is one of them. */
static cx_usize services_live;
_Thread_local int par_service;
/* Whether this is the thread a program's `main` runs on, whose loops have the main pool. */
_Thread_local int cx_rt_main_thread;

void cx_service_started(void) {
    __atomic_store_n(&out_shared, 1, __ATOMIC_RELEASE);
    __atomic_fetch_add(&services_live, 1, __ATOMIC_ACQ_REL);
}

void cx_service_enter(void) { par_service = 1; }

void cx_service_leave(void) { __atomic_fetch_sub(&services_live, 1, __ATOMIC_ACQ_REL); }

/* Set by calx_thread.c once a `Global` has a cell: drops what each holds and empties it
 * (CLX-738). The program's end, a test's and a static library's run's each call it before the
 * leak check, so a value left in one is dropped as any other the program owned is. */
void (*cx_globals_end)(void);
static void globals_end(void) {
    void (*end)(void) = __atomic_load_n(&cx_globals_end, __ATOMIC_ACQUIRE);
    if (end) end();
}

/* The stack each thread of a Calx program has (D135): 8 MiB, the main thread's on Linux and macOS,
 * and on Windows too, where the driver links programs so. Windows would make it 1 MiB, glibc what
 * `ulimit -s` says and macOS 512 KiB, so the same program could recurse deeply enough on one
 * system and overflow on another. It's address space kept for the stack, not memory: pages are
 * only taken as the stack grows into them. */
#define CX_THREAD_STACK ((cx_usize)8 << 20)
#if defined(__arm__)
#define CX_ARM_GUARD ((cx_usize)2 << 20)
#endif

/* A call that goes past the end of the stack panics, as any other bug does, with the message and
 * the trace. The panic runs on stack kept for it: on Windows the end of the thread's own, which
 * `SetThreadStackGuarantee` holds back until the stack overflows, and elsewhere a stack of its
 * own the signal is taken on. Both are this big, room for the trace to read the line tables. */
#define CX_PANIC_STACK ((cx_usize)256 << 10)

CX_COLD void cx_panic_text(const char* at, const char* message);

CX_COLD void overflow_panic(void) {
    cx_panic_text("<stack>", "the calls went deeper than the thread's 8 MiB stack holds");
}

/* Whether `isolate` can catch a stack that overflowed at the instruction `pc` (see "catching
 * panics" below). */
void catch_overflow(uintptr_t pc, void* context);
#ifdef __APPLE__
int catch_return(void* context);
#endif

/* This thread's stack: its lowest address, and the end it grows down from. */
static _Thread_local uintptr_t stack_low, stack_high;

#ifndef __APPLE__
_Thread_local void* cx_fault_to;
#endif

#ifdef _WIN32
static LONG WINAPI overflow_handler(EXCEPTION_POINTERS* e) {
    if (cx_fault_to && e->ExceptionRecord->ExceptionCode == EXCEPTION_ACCESS_VIOLATION) {
        *e->ContextRecord = *(CONTEXT*)cx_fault_to;
        cx_fault_to = 0;
        return EXCEPTION_CONTINUE_EXECUTION;
    }
    if (e->ExceptionRecord->ExceptionCode == EXCEPTION_STACK_OVERFLOW) {
#if defined(_M_ARM64) || defined(__aarch64__)
        catch_overflow((uintptr_t)e->ContextRecord->Pc, e->ContextRecord);
#else
        catch_overflow((uintptr_t)e->ContextRecord->Rip, e->ContextRecord);
#endif
        overflow_panic();
    }
    return EXCEPTION_CONTINUE_SEARCH;
}

/* On each thread as it starts. */
static void overflow_thread_begin(void) {
    ULONG keep = (ULONG)CX_PANIC_STACK;
    SetThreadStackGuarantee(&keep);
    ULONG_PTR low = 0, high = 0;
    GetCurrentThreadStackLimits(&low, &high);
    stack_low = (uintptr_t)low;
    stack_high = (uintptr_t)high;
}

static void overflow_thread_end(void) {}

static void overflow_start(void) {
    AddVectoredExceptionHandler(1, overflow_handler);
    overflow_thread_begin();
}
#else
/* The stack the signal is taken on. */
static _Thread_local void* signal_stack;

#ifndef CX_STATICLIB
static void fatal_signal(int sig, siginfo_t* info);
#endif

/* A fault just below the stack's end is the stack overflowing into the pages kept below it, which
 * are a page for a thread and a megabyte for the main thread. Any other goes to the program's
 * panic hook if it has one, and is left to the system if not, which ends the program as it would
 * without the handler. */
/* The instruction that faulted, from the context the handler is given, or 0 where it isn't known. */
static uintptr_t fault_pc(void* context) {
    ucontext_t* u = (ucontext_t*)context;
#if defined(__APPLE__) && defined(__aarch64__)
#ifdef __darwin_arm_thread_state64_get_pc
    return (uintptr_t)__darwin_arm_thread_state64_get_pc(u->uc_mcontext->__ss);
#else
    return (uintptr_t)u->uc_mcontext->__ss.__pc;
#endif
#elif defined(__APPLE__) && defined(__x86_64__)
    return (uintptr_t)u->uc_mcontext->__ss.__rip;
#elif defined(__linux__) && defined(__x86_64__)
    return (uintptr_t)u->uc_mcontext.gregs[REG_RIP];
#elif defined(__linux__) && defined(__aarch64__)
    return (uintptr_t)u->uc_mcontext.pc;
#elif defined(__linux__) && defined(__arm__)
    return (uintptr_t)u->uc_mcontext.arm_pc;
#else
    (void)u;
    return 0;
#endif
}

uintptr_t cx_signal_pc(void* context) { return fault_pc(context); }

#if defined(__arm__)
void cx_stack_bounds(uintptr_t* low, uintptr_t* high) {
    *low = stack_low;
    *high = stack_high;
}
#endif

static void overflow_handler(int sig, siginfo_t* info, void* context) {
#ifndef __APPLE__
    /* A look at a stack read memory that isn't there, or a signature that's wrong (calx_stacks.c). */
    if (cx_fault_to && info->si_code > 0) {
        sigjmp_buf* to = (sigjmp_buf*)cx_fault_to;
        cx_fault_to = 0;
        siglongjmp(*to, 1);
    }
#endif
    uintptr_t at = (uintptr_t)info->si_addr, low = stack_low;
    /* An illegal instruction's address is its own, and code can be mapped right below a stack. */
    if (sig != SIGILL && info->si_code > 0 && low && at < low + 4096 && low - at <= ((uintptr_t)2 << 20)) {
#if defined(__arm__)
        cx_stopped_at = fault_pc(context);
#endif
        catch_overflow(fault_pc(context), context);
#ifdef __APPLE__
        /* Caught on macOS: the handler returns to the jump, as Darwin needs (see `catch_return`). */
        if (catch_return(context)) return;
#endif
        overflow_panic();
    }
#ifndef CX_STATICLIB
    if (__atomic_load_n(&hook_armed, __ATOMIC_ACQUIRE)) fatal_signal(sig, info);
#endif
    signal(sig, SIG_DFL);
    if (info->si_code <= 0) raise(sig);
}

#ifndef MAP_STACK
#define MAP_STACK 0 /* macOS's stacks are plain memory */
#endif

static void overflow_thread_begin(void) {
#if defined(__APPLE__)
    /* macOS gives a thread's stack by its top. */
    pthread_t self = pthread_self();
    stack_high = (uintptr_t)pthread_get_stackaddr_np(self);
    stack_low = stack_high - pthread_get_stacksize_np(self);
#else
    pthread_attr_t attr;
    if (pthread_getattr_np(pthread_self(), &attr) == 0) {
        void* low;
        size_t size;
        if (pthread_attr_getstack(&attr, &low, &size) == 0) {
            stack_low = (uintptr_t)low;
            stack_high = stack_low + size;
        }
        pthread_attr_destroy(&attr);
    }
#if defined(__linux__) && !defined(__GLIBC__)
    /* For the main thread musl gives only the part of the stack used so far. It can grow to the
     * limit, counted from its very end, which the program's path, the last thing there, is in the
     * page of. */
    if (getpid() == (pid_t)syscall(SYS_gettid)) {
        const char* path = (const char*)getauxval(AT_EXECFN);
        struct rlimit most;
        if (path && getrlimit(RLIMIT_STACK, &most) == 0 && most.rlim_cur != RLIM_INFINITY) {
            stack_high = ((uintptr_t)path + strlen(path) + 4096) & ~(uintptr_t)4095;
            stack_low = most.rlim_cur < stack_high ? stack_high - (uintptr_t)most.rlim_cur : 4096;
        }
    }
#endif
#endif
    void* p = mmap(NULL, CX_PANIC_STACK, PROT_READ | PROT_WRITE, MAP_PRIVATE | MAP_ANONYMOUS | MAP_STACK, -1, 0);
    if (p == MAP_FAILED) return;
    stack_t s = {.ss_sp = p, .ss_size = CX_PANIC_STACK, .ss_flags = 0};
    if (sigaltstack(&s, NULL) == 0) signal_stack = p;
    else munmap(p, CX_PANIC_STACK);
}

static void overflow_thread_end(void) {
    if (!signal_stack) return;
    stack_t off = {.ss_sp = NULL, .ss_size = 0, .ss_flags = SS_DISABLE};
    sigaltstack(&off, NULL);
    munmap(signal_stack, CX_PANIC_STACK);
    signal_stack = NULL;
}

static void overflow_start(void) {
    struct sigaction a;
    memset(&a, 0, sizeof a);
    a.sa_sigaction = overflow_handler;
    a.sa_flags = SA_SIGINFO | SA_ONSTACK;
    sigemptyset(&a.sa_mask);
    sigaction(SIGSEGV, &a, NULL);
    sigaction(SIGBUS, &a, NULL);
#ifdef CX_WALK_ILL
    sigaction(SIGILL, &a, NULL);
#endif
    overflow_thread_begin();
}
#endif

/* --- the program's threads (CLX-850) --------------------------------------------------------
 * A list of the threads std.stacks can look at, which each thread is in while it runs. */

static cx_thread_rec* threads_first;
static _Thread_local cx_thread_rec* thread_mine;
#ifdef _WIN32
static SRWLOCK threads_lock = SRWLOCK_INIT;
static void threads_take(void) { AcquireSRWLockExclusive(&threads_lock); }
void cx_threads_unlock(void) { ReleaseSRWLockExclusive(&threads_lock); }
#else
static pthread_mutex_t threads_lock = PTHREAD_MUTEX_INITIALIZER;
static void threads_take(void) { pthread_mutex_lock(&threads_lock); }
void cx_threads_unlock(void) { pthread_mutex_unlock(&threads_lock); }
#endif

/* Takes the list's lock, or gives 0 if it can't within `ns` nanoseconds. */
int cx_threads_lock(cx_u64 ns) {
    for (cx_u64 start = cx_clock_ns();;) {
#ifdef _WIN32
        if (TryAcquireSRWLockExclusive(&threads_lock)) return 1;
        if (cx_clock_ns() - start >= ns) return 0;
        Sleep(1);
#else
        if (pthread_mutex_trylock(&threads_lock) == 0) return 1;
        if (cx_clock_ns() - start >= ns) return 0;
        struct timespec t = {0, 100000};
        nanosleep(&t, NULL);
#endif
    }
}

cx_thread_rec* cx_threads_first(void) { return threads_first; }
cx_thread_rec* cx_thread_mine(void) { return thread_mine; }

static const void* ctx_of_thread(void);

/* This thread joins the list, once its stack is known, with a record that lasts until it leaves. */
static void thread_join_list(cx_thread_rec* t) {
    t->prev = 0;
    t->look = 0;
    t->os = 0;
    t->name = thread_name;
    t->context = ctx_of_thread();
    t->low = stack_low;
    t->high = stack_high;
#if defined(_WIN32)
    HANDLE me = 0;
    if (DuplicateHandle(GetCurrentProcess(), GetCurrentThread(), GetCurrentProcess(), &me, 0, FALSE, DUPLICATE_SAME_ACCESS)) t->os = me;
    t->id = GetCurrentThreadId();
#elif defined(__APPLE__)
    uint64_t id = 0;
    pthread_threadid_np(NULL, &id);
    t->id = id;
    t->os = (void*)pthread_self();
#else
    t->id = (cx_u64)syscall(SYS_gettid);
#endif
    /* First, since a look asks a thread as soon as it's in the list, and its handler reads this. */
    thread_mine = t;
    threads_take();
    t->next = threads_first;
    if (t->next) t->next->prev = t;
    threads_first = t;
    cx_threads_unlock();
}

/* Set by calx_stacks.c once it's ready to look: what a look keeps for a thread is given back, or left
 * to the look that's under way. */
void (*cx_look_thread_ends)(struct cx_look* look);

static void thread_leave_list(void) {
    cx_thread_rec* t = thread_mine;
    if (!t) return;
    /* First, so that a look's signal that still comes finds nothing. */
    thread_mine = 0;
    threads_take();
    if (t->prev) t->prev->next = t->next;
    else threads_first = t->next;
    if (t->next) t->next->prev = t->prev;
    if (t->look) cx_look_thread_ends(t->look);
    cx_threads_unlock();
#ifdef _WIN32
    if (t->os) CloseHandle(t->os);
#endif
}

int cx_looks_over;

void cx_looks_end(void) {
#ifdef _WIN32
    /* With no thread in the list there's nothing to look at. A library that C called before it started
     * ends the process like that, and there's no clock to wait by then. */
    if (!__atomic_load_n(&threads_first, __ATOMIC_ACQUIRE)) return;
    if (!cx_threads_lock(2000000000)) return;
    cx_looks_over = 1;
    cx_threads_unlock();
#endif
}

/* Ends the process at once, as the program ending itself. */
__attribute__((noreturn)) void end_now(int status) {
    cx_looks_end();
    _Exit(status);
}

/* Starts a thread on `run(arg)` with that stack, giving it in `*thread`: 0, or the error,
 * `GetLastError`'s or `pthread_create`'s. A look leaves out one that's `hidden`. */
#ifdef _WIN32
typedef struct {
    LPTHREAD_START_ROUTINE run;
    void* arg;
    cx_thread_rec rec;
#ifdef CX_STATICLIB
    HMODULE self;
#endif
} os_start;

static DWORD WINAPI os_thread_main(LPVOID p) {
    os_start* s = (os_start*)p;
    overflow_thread_begin();
    thread_join_list(&s->rec);
    DWORD r = s->run(s->arg);
    thread_leave_list();
    overflow_thread_end();
#ifdef CX_STATICLIB
    HMODULE self = s->self;
    free(s);
    if (self) FreeLibraryAndExitThread(self, r);
#else
    free(s);
#endif
    return r;
}

/* Each thread a library starts holds the DLL its code is in, and lets go of it as it ends, so a host
 * that unloads the DLL while one still runs, or is on its way out, doesn't take the code from under
 * it: the DLL goes with the last of them. */
static int start_thread(HANDLE* thread, LPTHREAD_START_ROUTINE run, void* arg, int hidden) {
    os_start* s = (os_start*)malloc(sizeof *s);
    if (!s) return ERROR_NOT_ENOUGH_MEMORY;
    s->run = run;
    s->arg = arg;
    s->rec.hidden = hidden;
#ifdef CX_STATICLIB
    if (!GetModuleHandleExW(GET_MODULE_HANDLE_EX_FLAG_FROM_ADDRESS, (LPCWSTR)(void*)os_thread_main, &s->self)) s->self = NULL;
#endif
    *thread = CreateThread(NULL, CX_THREAD_STACK, os_thread_main, s, STACK_SIZE_PARAM_IS_A_RESERVATION, NULL);
    if (*thread) return 0;
    int e = (int)GetLastError();
#ifdef CX_STATICLIB
    if (s->self) FreeLibrary(s->self);
#endif
    free(s);
    return e;
}

int cx_os_thread(HANDLE* thread, LPTHREAD_START_ROUTINE run, void* arg) { return start_thread(thread, run, arg, 0); }

/* A handler of the console's events, which is the process's, not a library's: one left behind by a DLL
 * that has been unloaded is called all the same. So it holds the DLL, as a thread does, until it's taken
 * back. That's done on a thread of its own, which nothing waits for: Windows holds a lock while a
 * handler runs, and a host's may run for as long as the host takes to end, waiting for the very
 * `calx_shutdown` that takes this one back. */
#ifdef CX_STATICLIB
static DWORD WINAPI console_unhook(LPVOID handler) {
    HMODULE self = NULL;
    SetConsoleCtrlHandler((PHANDLER_ROUTINE)handler, FALSE);
    GetModuleHandleExW(GET_MODULE_HANDLE_EX_FLAG_FROM_ADDRESS | GET_MODULE_HANDLE_EX_FLAG_UNCHANGED_REFCOUNT, (LPCWSTR)handler, &self);
    if (self) FreeLibraryAndExitThread(self, 0);
    return 0;
}
#endif
void cx_console_hook(PHANDLER_ROUTINE handler, int on) {
#ifdef CX_STATICLIB
    HMODULE self;
    if (!on) {
        /* If no thread starts, the DLL stays, and its handler, which leaves every event to the next. */
        HANDLE t = cx_rt_os_ending() ? NULL : CreateThread(NULL, 64 * 1024, console_unhook, (LPVOID)handler, STACK_SIZE_PARAM_IS_A_RESERVATION, NULL);
        if (t) CloseHandle(t);
        return;
    }
    GetModuleHandleExW(GET_MODULE_HANDLE_EX_FLAG_FROM_ADDRESS, (LPCWSTR)handler, &self);
#endif
    if (on) SetConsoleCtrlHandler(handler, TRUE);
}
int cx_os_thread_hidden(HANDLE* thread, LPTHREAD_START_ROUTINE run, void* arg) { return start_thread(thread, run, arg, 1); }
#else
typedef struct {
    void* (*run)(void*);
    void* arg;
    cx_thread_rec rec;
} os_start;

/* However the thread ends, by returning or by C code's `pthread_exit`. */
static void os_thread_end(void* p) {
    thread_leave_list();
    overflow_thread_end();
    free(p);
}

/* Keep the thread off the list while pthreads sets up and takes down the cleanup handler.
 * On Armv7 the outermost frame returns to musl, which has no frame chain. Keep a caller
 * in the runtime for a look that catches the first or last instructions around run. */
#if defined(__arm__)
__attribute__((noinline))
#endif
static void* os_thread_run(os_start* s) {
    thread_join_list(&s->rec);
    void* r = s->run(s->arg);
    thread_leave_list();
    return r;
}

static void* os_thread_main(void* p) {
    os_start* s = (os_start*)p;
    void* r;
    overflow_thread_begin();
    pthread_cleanup_push(os_thread_end, s);
    r = os_thread_run(s);
    pthread_cleanup_pop(1);
    return r;
}

static int start_thread(pthread_t* thread, void* (*run)(void*), void* arg, int hidden) {
    os_start* s = (os_start*)malloc(sizeof *s);
    if (!s) return ENOMEM;
    s->run = run;
    s->arg = arg;
    s->rec.hidden = hidden;
    pthread_attr_t attr;
    int e = pthread_attr_init(&attr);
    if (!e) {
        e = pthread_attr_setstacksize(&attr, CX_THREAD_STACK);
#if defined(__arm__)
        /* clang has no -fstack-clash-protection for 32-bit Arm, so a function whose frame is bigger
         * than the pages kept below the stack could step over them. No frame is as big as this. */
        if (!e) e = pthread_attr_setguardsize(&attr, CX_ARM_GUARD);
#endif
        if (!e) e = pthread_create(thread, &attr, os_thread_main, s);
        pthread_attr_destroy(&attr);
    }
    if (e) free(s);
    return e;
}

int cx_os_thread(pthread_t* thread, void* (*run)(void*), void* arg) { return start_thread(thread, run, arg, 0); }
int cx_os_thread_hidden(pthread_t* thread, void* (*run)(void*), void* arg) { return start_thread(thread, run, arg, 1); }
#endif

/* Text for a panic message, or anything else written the way `print` writes. */
void panic_text(const char* s) { write_bytes(s, strlen(s)); }

/* --- std.env: the command line, as UTF-8 ------------------------------------------------- */

typedef struct {
    cx_u8* ptr;
    cx_usize len;
} arg_text;

static arg_text* args;
static cx_usize arg_count;

static void* must_alloc(size_t n) {
    void* p = malloc(n ? n : 1);
    if (!p) {
        fputs("calx: out of memory reading the command line\n", stderr);
        exit(101);
    }
    return p;
}

#ifdef _WIN32
/* Windows passes the command line as one UTF-16 string, so it's split here by the rules the
 * C runtime documents ("Parsing C command-line arguments"): the program's name ends at the next
 * quote if it starts with one, and at whitespace if not. Each later argument ends at whitespace
 * outside quotes. Backslashes are literal unless they come before a quote: then each pair gives
 * one backslash, and an odd one left over makes the quote literal. Inside quotes, `""` is a
 * literal quote. Converting to UTF-8 turns an unpaired surrogate into U+FFFD. */
static arg_text wide_text(const wchar_t* w, int n) {
    int bytes = n ? WideCharToMultiByte(CP_UTF8, 0, w, n, NULL, 0, NULL, NULL) : 0;
    arg_text a;
    a.ptr = must_alloc((size_t)bytes);
    a.len = (cx_usize)(bytes ? WideCharToMultiByte(CP_UTF8, 0, w, n, (char*)a.ptr, bytes, NULL, NULL) : 0);
    return a;
}

static void add_wide_arg(const wchar_t* w, int n) { args[arg_count++] = wide_text(w, n); }

static void read_args(void) {
    const wchar_t* p = GetCommandLineW();
    size_t n = wcslen(p);
    wchar_t* buf = must_alloc((n + 1) * sizeof(wchar_t));
    args = must_alloc((n / 2 + 2) * sizeof(arg_text)); /* each argument after the first takes 2 characters */
    int k = 0;
    if (*p == L'"') {
        for (p++; *p && *p != L'"'; p++) buf[k++] = *p;
        if (*p) p++;
    } else {
        for (; *p && *p != L' ' && *p != L'\t'; p++) buf[k++] = *p;
    }
    add_wide_arg(buf, k);
    for (;;) {
        while (*p == L' ' || *p == L'\t') p++;
        if (!*p) break;
        int quoted = 0;
        k = 0;
        for (;;) {
            size_t slashes = 0;
            while (*p == L'\\') slashes++, p++;
            if (*p == L'"') {
                for (size_t j = 0; j < slashes / 2; j++) buf[k++] = L'\\';
                if (slashes % 2) {
                    buf[k++] = L'"';
                    p++;
                } else if (quoted && p[1] == L'"') {
                    buf[k++] = L'"';
                    p += 2;
                } else {
                    quoted = !quoted;
                    p++;
                }
                continue;
            }
            for (size_t j = 0; j < slashes; j++) buf[k++] = L'\\';
            if (!*p || (!quoted && (*p == L' ' || *p == L'\t'))) break;
            buf[k++] = *p++;
        }
        add_wide_arg(buf, k);
    }
    free(buf);
}
#else
/* Linux passes bytes. Any that aren't UTF-8 become U+FFFD, one for each byte that doesn't start
 * a valid sequence, so every argument is a valid `String`. */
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

static void read_args(int argc, char** argv) {
    args = must_alloc((size_t)(argc > 0 ? argc : 1) * sizeof(arg_text));
    for (int i = 0; i < argc; i++) args[arg_count++] = byte_text(argv[i]);
}
#endif

/* `calx run` puts the full path of the file it built the program from in CALX_SCRIPT, which is
 * taken out of the environment here, before anything else runs, so a program this one starts
 * doesn't see it, unless `calx run` started that one too and gave it its own. */
static arg_text script;

static void take_script(void) {
#ifdef _WIN32
    DWORD size = GetEnvironmentVariableW(L"CALX_SCRIPT", NULL, 0);
    if (size == 0) return;
    wchar_t* w = must_alloc((size_t)size * sizeof(wchar_t));
    DWORD len = GetEnvironmentVariableW(L"CALX_SCRIPT", w, size);
    if (len > 0 && len < size) script = wide_text(w, (int)len);
    free(w);
    SetEnvironmentVariableW(L"CALX_SCRIPT", NULL);
#else
    const char* s = getenv("CALX_SCRIPT");
    if (!s) return;
    if (*s) script = byte_text(s);
    unsetenv("CALX_SCRIPT");
#endif
}

/* Declared by std/env.calx: the script's path, with no bytes when there's none. */
const cx_u8* cx_script(void) { return script.ptr; }
cx_usize cx_script_len(void) { return script.len; }

/* A test program's start, for `calx test` (CLX-87): `cx_start`, then the number of the test to
 * run, which `calx test` gives as the first argument, `--calx-test=N`. That's taken out of the
 * arguments, so a test sees them as a program run by itself would. -1 when there's none, and the
 * program lists its tests. -2 when running as a persistent worker (`--calx-test-worker=R,W`). */
#if defined(_WIN32)
static HANDLE test_in_h = INVALID_HANDLE_VALUE;
static HANDLE test_out_h = INVALID_HANDLE_VALUE;
static cx_u64 test_qpc_freq = 0;
#else
static int test_in_fd = -1;
static int test_out_fd = -1;
#endif
static cx_usize test_live_before = 0;
static cx_u64 test_t0_ns = 0;
static int test_dirty_flag = 0;
/* 1 in a program that `calx test` started to run its tests. */
static int test_program;

void cx_test_dirty(void) { __atomic_store_n(&test_dirty_flag, 1, __ATOMIC_RELAXED); }

/* The name of the test that's running, for std.check, with no bytes in any other program. */
static cx_str test_running;
static cx_u64 test_parts;
void cx_test_named(cx_str name) {
    test_running = name;
    __atomic_store_n(&test_parts, 0, __ATOMIC_RELAXED);
}
const cx_u8* cx_test_name(void) { return test_running.ptr; }
cx_usize cx_test_name_len(void) { return test_running.len; }
/* Which of the test's calls of std.check this is, from 1. */
cx_u64 cx_test_part(void) { return test_running.len == 0 ? 1 : __atomic_add_fetch(&test_parts, 1, __ATOMIC_RELAXED); }

static cx_u64 test_monotonic_ns(void) {
#if defined(_WIN32)
    LARGE_INTEGER now;
    if (!test_qpc_freq) {
        LARGE_INTEGER f;
        QueryPerformanceFrequency(&f);
        test_qpc_freq = f.QuadPart > 0 ? (cx_u64)f.QuadPart : 1;
    }
    QueryPerformanceCounter(&now);
    cx_u64 q = (cx_u64)now.QuadPart;
    cx_u64 sec = q / test_qpc_freq;
    cx_u64 rem = q % test_qpc_freq;
    return sec * 1000000000ull + (rem * 1000000000ull) / test_qpc_freq;
#else
    struct timespec ts;
    clock_gettime(CLOCK_MONOTONIC, &ts);
    return (cx_u64)ts.tv_sec * 1000000000ull + (cx_u64)ts.tv_nsec;
#endif
}

cx_i64 cx_test_start(int argc, char** argv) {
    cx_start(argc, argv);
    /* `calx test --workers N`, and `--compare`, which runs each test on one and on many. */
    const char* workers = getenv("CALX_TEST_WORKERS");
    if (workers) {
        cx_usize n = 0;
        while (*workers >= '0' && *workers <= '9' && n <= 1024) n = n * 10 + (cx_usize)(*workers++ - '0');
        if (n && n <= 1024) cx_set_workers(n);
    }
    /* `--timeout`: it can be ended at any point, and what it wrote until then says how far it came. */
    if (getenv("CALX_TEST_TIMEOUT")) out_room = 0;
#ifdef __linux__
    /* A test ends when `calx test` does, however that ended. Windows has a job for that. */
    prctl(PR_SET_PDEATHSIG, SIGKILL);
#endif
    static const char wflag[] = "--calx-test-worker=";
    const cx_usize wn = sizeof wflag - 1;
    if (arg_count >= 2 && args[1].len > wn && memcmp(args[1].ptr, wflag, wn) == 0) {
        cx_u64 rv = 0, wv = 0;
        cx_usize i = wn;
        int ok = 1;
        if (i >= args[1].len || args[1].ptr[i] < '0' || args[1].ptr[i] > '9') ok = 0;
        while (ok && i < args[1].len && args[1].ptr[i] >= '0' && args[1].ptr[i] <= '9') {
            cx_u64 d = (cx_u64)(args[1].ptr[i++] - '0');
            if (rv > (UINT64_MAX - d) / 10) ok = 0;
            else rv = rv * 10 + d;
        }
        if (ok && (i >= args[1].len || args[1].ptr[i++] != ',')) ok = 0;
        if (ok && (i >= args[1].len || args[1].ptr[i] < '0' || args[1].ptr[i] > '9')) ok = 0;
        while (ok && i < args[1].len && args[1].ptr[i] >= '0' && args[1].ptr[i] <= '9') {
            cx_u64 d = (cx_u64)(args[1].ptr[i++] - '0');
            if (wv > (UINT64_MAX - d) / 10) ok = 0;
            else wv = wv * 10 + d;
        }
#if !defined(_WIN32)
        if (rv > 100000 || wv > 100000) ok = 0;
#endif
        if (ok && i == args[1].len) {
#if defined(_WIN32)
            test_in_h = (HANDLE)(uintptr_t)rv;
            test_out_h = (HANDLE)(uintptr_t)wv;
#else
            test_in_fd = (int)rv;
            test_out_fd = (int)wv;
#endif
            memmove(&args[1], &args[2], (arg_count - 2) * sizeof(arg_text));
            arg_count--;
            test_program = 1;
            return -2;
        }
    }
    static const char flag[] = "--calx-test=";
    const cx_usize n = sizeof flag - 1;
    if (arg_count < 2 || args[1].len <= n || memcmp(args[1].ptr, flag, n) != 0) return -1;
    cx_i64 which = 0;
    for (cx_usize i = n; i < args[1].len; i++) {
        cx_u8 c = args[1].ptr[i];
        if (c < '0' || c > '9' || which > 100000000) return -1;
        which = which * 10 + (c - '0');
    }
    memmove(&args[1], &args[2], (arg_count - 2) * sizeof(arg_text));
    arg_count--;
    test_program = 1;
    return which;
}

cx_i64 cx_test_worker_next(void) {
    cx_i64 idx = -1;
    char* p = (char*)&idx;
    size_t got = 0;
#if defined(_WIN32)
    if (test_in_h == INVALID_HANDLE_VALUE) return -1;
    while (got < sizeof idx) {
        DWORD n = 0;
        if (!ReadFile(test_in_h, p + got, (DWORD)(sizeof idx - got), &n, NULL) || n == 0) return -1;
        got += (size_t)n;
    }
#else
    if (test_in_fd < 0) return -1;
    while (got < sizeof idx) {
        ssize_t n = read(test_in_fd, p + got, sizeof idx - got);
        if (n < 0) {
            if (errno == EINTR) continue;
            return -1;
        }
        if (n == 0) return -1;
        got += (size_t)n;
    }
#endif
    __atomic_store_n(&test_dirty_flag, 0, __ATOMIC_RELAXED);
    exit_status = 0;
    test_live_before = cx_alloc_live();
    test_t0_ns = test_monotonic_ns();
    return idx;
}

int cx_test_worker_done(int status) {
    /* The next test on this worker starts with every `Global` empty. */
    globals_end();
    flush_out();
    fflush(stdout);
    fflush(stderr);
    double elapsed_ms = (double)(test_monotonic_ns() - test_t0_ns) / 1e6;
    if (status == 0 && exit_status != 0) status = exit_status;
    int dirty = __atomic_load_n(&test_dirty_flag, __ATOMIC_RELAXED);
#ifdef CX_DEBUG
    if (status == 0) {
        cx_usize live_now = cx_alloc_live();
        if (live_now > test_live_before) {
            cx_usize leaked = live_now - test_live_before;
            fprintf(stderr, "calx: %llu allocation%s never freed; this is a bug in calx, please report it\n",
                    (unsigned long long)leaked, leaked == 1 ? " was" : "s were");
            if (!cx_alloc_report()) fputs("calx: run it with CALX_LEAKS=1 to see where each was allocated\n", stderr);
            fflush(stderr);
            status = 102;
            dirty = 1;
        }
    }
#endif
    int recycle = (dirty || status != 0) ? 1 : 0;
    struct {
        int32_t status;
        int32_t recycle;
        double ms;
    } rep;
    rep.status = (int32_t)status;
    rep.recycle = (int32_t)recycle;
    rep.ms = elapsed_ms;
    const char* p = (const char*)&rep;
    size_t sent = 0;
#if defined(_WIN32)
    while (sent < sizeof rep) {
        DWORD n = 0;
        if (!WriteFile(test_out_h, p + sent, (DWORD)(sizeof rep - sent), &n, NULL) || n == 0) return 1;
        sent += (size_t)n;
    }
#else
    while (sent < sizeof rep) {
        ssize_t n = write(test_out_fd, p + sent, sizeof rep - sent);
        if (n < 0) {
            if (errno == EINTR) continue;
            return 1;
        }
        sent += (size_t)n;
    }
#endif
    return recycle;
}

/* Declared by std/env.calx. Argument 0 is the program's name. */
cx_usize cx_arg_count(void) { return arg_count; }
const cx_u8* cx_arg(cx_usize i) { return args[i].ptr; }
cx_usize cx_arg_len(cx_usize i) { return args[i].len; }


/* std.env info/vars and std.time live in calx_rt_sys.c. */
#ifdef _WIN32
cx_u64 cx_rt_counter_hz;
#define counter_hz cx_rt_counter_hz
#endif

/* 1 once a program has started here: a Calx library loaded into another program never does. */
int cx_is_program;

/* 0 before the runtime starts, 1 while it runs, 2 once a static library's host has ended it, and
 * 3 once a panic in a static library has stopped it (see "C calling in" below). */
int rt_state;

#ifdef __linux__
/* In calx_proc.c, which a program has only when it starts others: when this program was run again
 * as the helper that starts a child to measure, it starts it and exits, never returning. */
extern void cx_proc_helper(int argc, char** argv) __attribute__((weak));
#endif

void cx_start(int argc, char** argv) {
#ifdef __linux__
    if (cx_proc_helper) cx_proc_helper(argc, argv);
#endif
    cx_is_program = 1;
#ifdef _WIN32
    (void)argc;
    (void)argv;
    /* The same bytes on every platform: no "\n" to "\r\n" translation, and UTF-8 in a console. */
    _setmode(_fileno(stdin), _O_BINARY);
    _setmode(_fileno(stdout), _O_BINARY);
    _setmode(_fileno(stderr), _O_BINARY);
    SetConsoleOutputCP(CP_UTF8);
    LARGE_INTEGER hz;
    QueryPerformanceFrequency(&hz);
    counter_hz = (cx_u64)hz.QuadPart;
    read_args();
#else
    /* A write to a pipe or a socket whose reader has gone fails with EPIPE, rather than ending
     * the program, as in Python and Rust, and as Windows has it. Whether `println` could end a
     * program used to depend on whether it had made an HTTP request, as libcurl's loading ignored
     * it (CLX-433). The programs it starts get the default back (see calx_proc.c). After the
     * helper above, which starts its child with the default as it was given it. */
    signal(SIGPIPE, SIG_IGN);
    read_args(argc, argv);
#endif
    take_script();
    overflow_start();
    memcpy(thread_name, "main", 5);
    cx_rt_main_thread = 1;
    static cx_thread_rec main_rec;
    thread_join_list(&main_rec);
    __atomic_store_n(&rt_state, 1, __ATOMIC_RELEASE);
}

/* --- C calling in (CLX-333, CLX-334) --------------------------------------------------------
 * An `@export_c` function can be called by C on any thread, one the runtime started or one it
 * didn't, such as a host's own or a C library's. What the runtime keeps for each thread, its
 * allocator's heap and the errors std's calls leave, is set up the first time a thread needs it,
 * so a thread it didn't start runs Calx code as one it did. What's for the whole process is set
 * up once: in a program by `main`, before any Calx runs, and in a static library by its host's
 * call to `calx_init`, which must come before any call into the library. A call before it, or
 * after `calx_shutdown`, is refused: it says so and ends the process, as a panic does. */

CX_COLD void refuse_call(const char* name, int state) {
    fprintf(stderr, "calx: C called `%s` %s, so the runtime %s\n", name,
            state == 0 ? "before `calx_init`" : "after `calx_shutdown`",
            state == 0 ? "hasn't started; call `calx_init` first" : "has ended; call `calx_init` again first");
    fflush(stderr);
    end_now(101);
}

void cx_export_enter(const char* name) {
    int state = __atomic_load_n(&rt_state, __ATOMIC_ACQUIRE);
    if (__builtin_expect(state != 1, 0)) refuse_call(name, state);
}

/* A program some of whose functions C can call: they can be called on threads of C's, which
 * write to the same output as the program's own, so writing takes the lock from the start. */
void cx_foreign_threads(void) { __atomic_store_n(&out_shared, 1, __ATOMIC_RELEASE); }

int init_lock;

#ifdef CX_DEBUG
/* Set by calx_sync.c in a program that asks for its `Global`s to be taken in one order, and called by
 * calx_thread.c: before one is taken, 0, and with its cell's lock, once it has been, 1, and as it's put back
 * or the program's end empties it, 2. */
void (*cx_global_order)(const void* cell, const char* name, const char* at, int step);
#endif

#ifdef CX_STATICLIB
/* Each time `calx_init` starts the library counts one more run, from 1, and the last run that
 * has stopped, by a panic or `calx_shutdown`, is `lib_stopped`. A thread works for the run it
 * started in, or for the one whose `@export_c` function it's in, and a thread of a run that has
 * stopped is told so (CLX-407). */
cx_u32 lib_runs, lib_stopped;
_Thread_local cx_u32 lib_my_run;
/* Set once the library has panicked, after which the memory the panic left can't be told from a
 * leak. */
int lib_ever_panicked;
/* Set by calx_thread.c once a thread has waited on a queue, or a `Global` has been used: wakes
 * every thread waiting on a queue or for a `Global`'s value, so a thread of a run that has
 * stopped sees it has. */
void (*cx_staticlib_wake)(void);
/* The same for calx_sync.c, once a thread has slept on something of std.sync's. */
void (*cx_staticlib_wake_sync)(void);
/* The same for calx_signal.c, once the library handles a signal or waits for one. With 1, for `calx_shutdown`, it also
 * gives the host back what it had for each. */
void (*cx_staticlib_signals)(int over);
void lib_tell_threads(void) {
    __atomic_store_n(&lib_stopped, __atomic_load_n(&lib_runs, __ATOMIC_ACQUIRE), __ATOMIC_SEQ_CST);
#ifdef _WIN32
    /* None is left to wake, or to say that it has seen it, and one may have ended with a lock. */
    if (cx_rt_os_ending()) return;
#endif
    /* After the store, so a thread about to wait either sees it or is woken (see calx_thread.c). */
    void (*wake)(void) = __atomic_load_n(&cx_staticlib_wake, __ATOMIC_SEQ_CST);
    if (wake) wake();
    wake = __atomic_load_n(&cx_staticlib_wake_sync, __ATOMIC_SEQ_CST);
    if (wake) wake();
    void (*signals)(int) = __atomic_load_n(&cx_staticlib_signals, __ATOMIC_SEQ_CST);
    if (signals) signals(0);
}
void lib_forget_panic(void);
#endif
/* Set once `isolate` has caught a panic, after which what the code inside it made, and leaves
 * allocated, can't be told from a leak (CLX-535). */
int catch_ever;

#ifdef CX_DEBUG
#if defined(CX_STATICLIB) && !defined(_WIN32)
static pid_t lib_first_pid; /* the process `calx_init` first ran in */
#endif
/* For a debug build's leak check as the runtime ends: the blocks still allocated, or 0 when they
 * can't be told from a leak. A thread `Thread.spawn` started that's still running owns what it
 * holds, and stops where it is, and once `isolate` has caught a panic, what the code inside made
 * is left allocated (CLX-535). Whether a thread is running is read before the blocks are
 * counted: a thread frees what it holds before it stops counting as running, so once none is,
 * what's counted is what's left. Counted first, the blocks of a thread that ended between the two
 * were taken for a leak, and the report of where each was allocated found none left (CLX-488). */
static cx_usize leak_count(void) {
#if defined(CX_STATICLIB) && !defined(_WIN32)
    /* In a process the host forked, what the threads that aren't in it held is left. */
    if (lib_first_pid != getpid()) return 0;
#endif
    if (__atomic_load_n(&services_live, __ATOMIC_ACQUIRE)) return 0;
    if (__atomic_load_n(&catch_ever, __ATOMIC_ACQUIRE)) return 0;
    /* A plugin's heap the program never freed counts as one, whatever it holds (CLX-74). */
    return cx_alloc_live() + cx_plugin_memory(1);
}
#endif

/* A static library's start, which its host calls before anything else in it: what `main`
 * does for a program, but for the command line, which is the host's, so std.env's `args` is
 * empty, and the handlers for a stack that overflows, since the host's own, such as Rust's,
 * are for the process. Calling it again while the runtime runs does nothing; calling it after
 * `calx_shutdown`, or after a panic stopped the library, starts it again. */
CX_EXPORT_C void calx_init(void) {
    while (__atomic_exchange_n(&init_lock, 1, __ATOMIC_ACQUIRE)) {
#ifdef _WIN32
        Sleep(0);
#else
        sched_yield();
#endif
    }
    int state = __atomic_load_n(&rt_state, __ATOMIC_ACQUIRE);
    if (state != 1) {
#ifdef _WIN32
        LARGE_INTEGER hz;
        QueryPerformanceFrequency(&hz);
        counter_hz = (cx_u64)hz.QuadPart;
#endif
        /* The host's threads call in whenever they like, so output always takes the lock. */
        __atomic_store_n(&out_shared, 1, __ATOMIC_RELEASE);
#if defined(CX_STATICLIB) && defined(CX_DEBUG) && !defined(_WIN32)
        if (!lib_first_pid) lib_first_pid = getpid();
#endif
#ifdef CX_STATICLIB
        /* Stopped by a panic, and not shut down: what it printed goes out first, and what its
         * `Global`s hold is dropped, so the new run starts with them empty, as after a shutdown. */
        if (state == 3) {
            flush_out();
            globals_end();
        }
        lib_forget_panic();
        __atomic_fetch_add(&lib_runs, 1, __ATOMIC_ACQ_REL);
#endif
        __atomic_store_n(&rt_state, 1, __ATOMIC_RELEASE);
    }
    __atomic_store_n(&init_lock, 0, __ATOMIC_RELEASE);
}

/* A static library's end: what it wrote is written out, and the terminal is put back as it was.
 * Threads the library started must have stopped, as its own stop function would see to; any
 * still waiting on a queue are woken, and told the library has stopped. The threads its loops ran
 * on have ended when this returns, after the loop that was still running on them. A debug build then
 * checks that everything Calx allocated was freed, as a program's end does, and gives 102 if not,
 * having said so; otherwise it gives 0. After a panic it gives 101, as a program that panicked
 * ends with, and doesn't check (CLX-407). */
CX_EXPORT_C int calx_shutdown(void) {
    int state = __atomic_load_n(&rt_state, __ATOMIC_ACQUIRE);
    if (state != 1 && state != 3) {
#ifdef CX_STATICLIB
        /* Shut down before from inside a loop, whose workers couldn't end then. */
        if (state == 2) cx_rt_par_end_main();
#endif
        return 0;
    }
#ifdef CX_STATICLIB
    lib_tell_threads();
#endif
    /* After its threads are told, so none puts a value back once the cells are emptied. */
    globals_end();
    __atomic_store_n(&rt_state, 2, __ATOMIC_RELEASE);
#ifdef CX_STATICLIB
    cx_rt_par_end_main();
#endif
    flush_out();
    cx_rt_term_end(1);
#ifdef CX_STATICLIB
    void (*signals)(int) = __atomic_load_n(&cx_staticlib_signals, __ATOMIC_SEQ_CST);
    if (signals) signals(1);
    cx_rt_term_disarm();
#endif
    if (state == 3) return 101;
#ifdef CX_DEBUG
    cx_usize live = leak_count();
#ifdef CX_STATICLIB
    if (__atomic_load_n(&lib_ever_panicked, __ATOMIC_ACQUIRE)) live = 0;
#endif
    if (live) {
        fprintf(stderr, "calx: %llu allocation%s never freed when the library was shut down\n", (unsigned long long)live,
                live == 1 ? " was" : "s were");
        if (!cx_alloc_report()) fputs("calx: run it with CALX_LEAKS=1 to see where each was allocated\n", stderr);
        fflush(stderr);
        return 102;
    }
#endif
    return 0;
}

#ifdef CX_STATICLIB
/* --- starting as the library loads (CLX-736) --------------------------------------------------
 * A library with an `@on_load` function starts itself: as the system loads it, this starts the
 * runtime, as `calx_init` does, and runs the function through `cx_staticlib_call`, so a panic in it
 * stops the library and goes to the host, as one in an `@export_c` call does, rather than end the
 * process. The function's thunk and its name are in the library's `__cx_load.c`, which the
 * compiler makes for each one, null for one without the function. Naming them here brings that
 * file and the function into a host's link from a static library whenever this file comes, as it
 * does for `calx_init` and for every `@export_c` function's call.
 *
 * A host that calls `calx_init` too finds the runtime running, and `calx_shutdown` and `calx_init`
 * start the library again without running the function again. A host may know nothing of Calx,
 * as a program a library is preloaded into doesn't, and never call `calx_shutdown`, so what the
 * library printed is written out as the process exits, or as the library is unloaded. */
static void lib_loaded_end(void) { flush_out_if_free(0); }

__attribute__((constructor)) static void lib_loaded(void) {
    void (*run)(void*) = cx_on_load;
    if (!run) return;
    calx_init();
    atexit(lib_loaded_end);
    (void)cx_staticlib_call(cx_on_load_name, run, NULL);
}
#endif

#ifdef CX_DEBUG
static void hook_dismiss(void);
#endif

int cx_finish(void) {
    take_exit_as(1);
    globals_end();
    flush_out();
#ifdef CX_DEBUG
    hook_dismiss();
    /* Debug builds count the blocks still allocated, and a program that ends with any left has
     * leaked: the compiler drops every value that owns memory (D76), so that's a compiler bug.
     * `leak_count` says when there's no check. */
    cx_usize live = leak_count();
    if (live) {
        fprintf(stderr, "calx: %llu allocation%s never freed; this is a bug in calx, please report it\n",
                (unsigned long long)live, live == 1 ? " was" : "s were");
        /* With CALX_LEAKS=1, where each was allocated (CLX-261). */
        if (!cx_alloc_report()) fputs("calx: run it with CALX_LEAKS=1 to see where each was allocated\n", stderr);
        fflush(stderr);
        return 102;
    }
#endif
    return 0;
}

void cx_print_str(cx_str s) { write_bytes(s.ptr, s.len); }

/* --- std.io --------------------------------------------------------------------------------
 * These are declared by std/io.calx as C functions, not in calx_rt.h. */

cx_out_to cx_err_begin(void) {
    cx_out_to was = {fmt_to, to_stderr};
    if (out_len && !par_buffered) flush_out();
    fmt_to = 0;
    to_stderr = 1;
    return was;
}

void cx_err_end(cx_out_to was) {
    fmt_to = (cx_String*)was.fmt;
    to_stderr = was.err;
}

void cx_out_write(const cx_u8* p, cx_usize n) {
    if (par_buffered) par_write(0, p, n);
    else out_bytes(p, n);
}

/* Inside a `parallel for`, output is written when the loop ends, in order. */
void cx_out_flush(void) {
    if (!par_buffered) flush_out();
}

/* As `cx_out_flush`, for std.io's `Stdout`: 0, -1 once standard output's reader has gone, or the
 * C library's errno for any other failure. */
cx_i32 cx_out_flush_checked(void) {
    if (par_buffered) return 0;
    return flush_out();
}

/* Whether standard output's reader has gone, so what's written to it is dropped (see `out_gone`). */
cx_u32 cx_out_gone(void) { return __atomic_load_n(&out_gone, __ATOMIC_RELAXED) ? 1 : 0; }

/* Whether standard output is a terminal. A Windows console reads ANSI escape codes only once a
 * program turns that on, which this does, and a console that can't, before Windows 10, counts as
 * no terminal, so a program that colors only a terminal's text never shows the codes raw. */
cx_u32 cx_out_is_terminal(void) {
#ifdef _WIN32
#ifndef ENABLE_VIRTUAL_TERMINAL_PROCESSING
#define ENABLE_VIRTUAL_TERMINAL_PROCESSING 0x0004
#endif
    HANDLE h = GetStdHandle(STD_OUTPUT_HANDLE);
    DWORD mode;
    if (h == NULL || h == INVALID_HANDLE_VALUE || !GetConsoleMode(h, &mode)) return 0;
    if (mode & ENABLE_VIRTUAL_TERMINAL_PROCESSING) return 1;
    return SetConsoleMode(h, mode | ENABLE_VIRTUAL_TERMINAL_PROCESSING) ? 1 : 0;
#else
    return isatty(1) ? 1 : 0;
#endif
}

/* Reads at most `n` bytes, returning 0 only at the end of the input. Output waiting in the
 * buffer is written first, since the program may be waiting for an answer to it. Standard input
 * that isn't open, as a service's or a detached process's may not be, reads as empty, and so does
 * a terminal that has hung up: Linux fails the read with EIO once a pseudo-terminal's other end
 * has closed, as when its window is, and with EIO or ENXIO after a hangup; macOS gives the end
 * itself. A program that handles `Hangup` then gets to clean up rather than panicking on a thread
 * that reads keys (CLX-531). */
cx_usize cx_in_read(cx_u8* p, cx_usize n) {
    if (par_depth) {
        /* Which iteration got which bytes would depend on timing. One thread or many, it's the same panic. */
        cx_panic_begin("<stdin>");
        panic_text("can't read standard input inside a `parallel for`");
        cx_panic_end();
    }
    if (n == 0) return 0;
    if (out_len) flush_out();
#ifdef _WIN32
    int r = _read(0, p, n > 0x40000000 ? 0x40000000u : (unsigned)n);
    if (r < 0 && errno == EBADF) return 0;
#else
    ssize_t r;
    do {
        r = read(0, p, n > 0x40000000 ? 0x40000000 : n);
    } while (r < 0 && errno == EINTR);
    if (r < 0 && errno == EBADF) return 0;
    /* Only a device ends this way: a disk that fails under a file still panics. */
    struct stat st;
    if (r < 0 && (errno == EIO || errno == ENXIO) && fstat(0, &st) == 0 && S_ISCHR(st.st_mode)) return 0;
#endif
    if (r < 0) {
        cx_panic_begin("<stdin>");
        panic_text("can't read standard input");
        cx_panic_end();
    }
    return (cx_usize)r;
}


/* std.term and std.process info live in calx_rt_sys.c. */
void cx_rt_flush_stdout_and_write(const void* p, size_t n) {
    int l = out_lock();
    flush_locked();
    if (n) {
        fwrite(p, 1, n, stdout);
        fflush(stdout);
    }
    out_unlock(l);
}
static cx_usize utf8_put(cx_u8* p, cx_u32 c) {
    if (c < 0x80) { p[0] = (cx_u8)c; return 1; }
    if (c < 0x800) { p[0] = (cx_u8)(0xC0 | (c >> 6)); p[1] = (cx_u8)(0x80 | (c & 0x3F)); return 2; }
    if (c < 0x10000) { p[0] = (cx_u8)(0xE0 | (c >> 12)); p[1] = (cx_u8)(0x80 | ((c >> 6) & 0x3F)); p[2] = (cx_u8)(0x80 | (c & 0x3F)); return 3; }
    p[0] = (cx_u8)(0xF0 | (c >> 18)); p[1] = (cx_u8)(0x80 | ((c >> 12) & 0x3F)); p[2] = (cx_u8)(0x80 | ((c >> 6) & 0x3F)); p[3] = (cx_u8)(0x80 | (c & 0x3F)); return 4;
}

/* Ends the program now with `code`, as returning from `main` does but for the leak check: the
 * terminal is put back, then what was printed is written. Inside a `parallel for`, which
 * iteration got here first would depend on timing, so that's a panic. */
void cx_process_exit(cx_u8 code) {
    if (par_depth) {
        cx_panic_begin("<exit>");
        panic_text("can't exit inside a `parallel for`");
        cx_panic_end();
    }
    /* What a test has left to check never runs, so that's no pass. */
    int early = test_program && code == 0;
    if (early) code = 1;
    exit_status = code;
    take_exit_as(1);
    flush_out();
    if (early) fputs("the test called `exit(0)`, so it didn't run to its end\n", stderr);
    fflush(stderr);
    end_now(code);
}


void cx_print_u64(cx_u64 v) {
    char buf[24];
    int n = cx_u64_text(v, buf + sizeof buf);
    write_bytes(buf + sizeof buf - n, (size_t)n);
}

void cx_print_i64(cx_i64 v) {
    char buf[24];
    int n = cx_u64_text(v < 0 ? (cx_u64)0 - (cx_u64)v : (cx_u64)v, buf + sizeof buf);
    if (v < 0) buf[sizeof buf - ++n] = '-';
    write_bytes(buf + sizeof buf - n, (size_t)n);
}

void cx_print_bool(cx_bool v) {
    if (v) write_bytes("true", 4);
    else write_bytes("false", 5);
}

void cx_print_rune(cx_rune c) {
    cx_u8 b[4];
    write_bytes(b, utf8_put(b, c));
}

/* A lone UTF-16 surrogate can't be written as UTF-8, so it prints as U+FFFD. */
void cx_print_char(cx_char c) { cx_print_rune(c >= 0xD800 && c <= 0xDFFF ? 0xFFFD : c); }

void cx_print_newline(void) { write_bytes("\n", 1); }

/* Floats are printed by calx_float.c, linked only into programs that print one. */

/* --- growing lists --------------------------------------------------------------------------- */

/* Grows a buffer of `*cap` elements to hold len + extra, keeping its first len elements, or with
 * `whole` all of it. */
static void* grow_keeping(void* ptr, cx_usize* cap, cx_usize len, cx_usize extra, cx_usize size, int whole) {
    /* No buffer can be bigger than half the address space. */
    cx_usize max = ((cx_usize)-1 / 2) / (size ? size : 1);
    if (len > max || extra > max - len) cx_panic_capacity();
    cx_usize need = len + extra, old = *cap;
    if (need <= old) return ptr;
    cx_usize n = old <= max / 2 ? old * 2 : max;
    if (n < need) n = need;
    cx_usize min_cap = size > 0 && size < 4 ? (16 / size) : 4;
    if (n < min_cap && max >= min_cap) n = min_cap;
    *cap = n;
    return cx_realloc_keep(ptr, old * size, n * size, (whole ? old : len) * size);
}

/* A list's elements past its length aren't kept: a list that reserved room it didn't use, and
 * then reserves more, copies what it holds, not the room. */
__attribute__((noinline)) void* cx_grow_to(void* ptr, cx_usize* cap, cx_usize len, cx_usize extra, cx_usize size) {
    return grow_keeping(ptr, cap, len, extra, size, 0);
}

__attribute__((noinline)) void* cx_deque_grow_to(void* ptr, cx_usize* head, cx_usize* cap, cx_usize len, cx_usize extra, cx_usize size) {
    cx_usize old = *cap;
    /* A deque's elements can be anywhere in its ring, so all of it is kept. */
    ptr = grow_keeping(ptr, cap, len, extra, size, 1);
    cx_usize n = *cap;
    if (n == old || *head + len <= old) return ptr;
    /* The ring wrapped: `a` elements from `head` to the old end, then `b` from the start. The
       shorter run moves, the one at the start to just past the old end if it fits there. */
    cx_usize a = old - *head, b = len - a;
    char* p = (char*)ptr;
    if (b <= a && b <= n - old) {
        memcpy(p + old * size, p, b * size);
    } else {
        memmove(p + (n - a) * size, p + *head * size, a * size);
        *head = n - a;
    }
    return ptr;
}


/* Arenas and parsing live in calx_rt_data.c. */

cx_String* cx_fmt_begin(cx_String* s) {
    cx_String* previous = fmt_to;
    fmt_to = s;
    return previous;
}

void cx_fmt_end(cx_String* previous) { fmt_to = previous; }

/* --- std.panic: a thread's context (CLX-533) ------------------------------------------------
 * Frames a thread pushes and pops around a unit of work, such as an entity's tick: each a short
 * text and up to four numbers, copied in, so a push is a few stores and no allocation. A panic
 * prints them after its message, innermost first, and gives them to the program's hook. A chunk
 * of a `parallel for` on a thread other than the loop's owner works under the frames its owner had
 * as the loop started, so a panic says what it would if the iterations ran one after another. */

_Static_assert(sizeof(((ctx_list*)0)->f) == CTX_LIST * sizeof(ctx_frame), "cx_ctx_list holds CTX_LIST frames");

_Thread_local ctx_stack my_ctx;
static const void* ctx_of_thread(void) { return &my_ctx; }

/* Declared by std/panic.calx. */
void cx_panic_push(const cx_u8* text, cx_usize len, cx_u32 values, cx_i64 a, cx_i64 b, cx_i64 c, cx_i64 d) {
    cx_u32 at = my_ctx.depth++;
    if (__builtin_expect(at >= CTX_FRAMES, 0)) return;
    ctx_frame* f = &my_ctx.f[at];
    if (len > CTX_TEXT) {
        len = CTX_TEXT;
        while (len && (text[len] & 0xC0) == 0x80) len--; /* cut where a rune starts */
    }
    if (len) memcpy(f->text, text, len);
    f->len = (cx_u32)len;
    f->values = values;
    f->value[0] = a;
    f->value[1] = b;
    f->value[2] = c;
    f->value[3] = d;
}

/* Declared by std/panic.calx: false if there's nothing to pop. */
cx_bool cx_panic_pop(void) {
    if (!my_ctx.depth) return 0;
    my_ctx.depth--;
    return 1;
}

/* The `i`th of the frames of the thread whose they are, `s`, innermost first, and then those of the
 * owners of the loops it's running a chunk of, as far out as `limit` of them; null past the last
 * that's kept. Gives how many are kept and how many more there were. Only reads memory, so a signal
 * handler can call it. */
static const ctx_frame* ctx_walk_from(const ctx_stack* s, int limit, cx_usize i, cx_usize* count, cx_usize* more) {
    const ctx_frame* got = 0;
    cx_usize n = 0, extra = 0;
    cx_u32 depth = s->depth;
    for (int hops = 0; s && hops <= limit; hops++) {
        cx_u32 kept = depth < CTX_FRAMES ? depth : CTX_FRAMES;
        extra += depth - kept;
        for (cx_u32 k = kept; k-- > 0;) {
            if (n == CTX_LIST) {
                extra++;
                continue;
            }
            if (n == i) got = &s->f[k];
            n++;
        }
        depth = s->outer_depth;
        s = s->outer;
    }
    if (count) *count = n;
    if (more) *more = extra;
    return got;
}

#define CTX_OWNERS 63

/* This thread's. */
static const ctx_frame* ctx_walk(cx_usize i, cx_usize* count, cx_usize* more) {
    return ctx_walk_from(&my_ctx, CTX_OWNERS, i, count, more);
}

static void ctx_collect_from(const ctx_stack* s, int limit, ctx_list* out) {
    cx_usize count, more;
    ctx_walk_from(s, limit, 0, &count, &more);
    out->n = (cx_u32)count;
    out->more = (cx_u32)more;
    for (cx_usize i = 0; i < count; i++) out->f[i] = *ctx_walk_from(s, limit, i, 0, 0);
}

void ctx_collect(ctx_list* out) { ctx_collect_from(&my_ctx, CTX_OWNERS, out); }

/* For a look (calx_stacks.c): the frames of a thread in the list, which it may be in the middle of
 * changing. With `owners`, those of the loops it's running chunks of too, which takes a thread that's
 * stopped: the owner's memory stays while the chunk runs. */
void cx_thread_context(const cx_thread_rec* t, int owners, ctx_list* out) {
    ctx_stack s = *(const ctx_stack*)t->context;
    ctx_collect_from(&s, owners ? CTX_OWNERS : 0, out);
    for (cx_u32 i = 0; i < out->n; i++) {
        if (out->f[i].len > CTX_TEXT) out->f[i].len = CTX_TEXT;
        if (out->f[i].values > CTX_VALUES) out->f[i].values = CTX_VALUES;
    }
}

static size_t put_u64(char* to, cx_u64 v) {
    char d[20];
    size_t n = 0;
    do {
        d[n++] = (char)('0' + v % 10);
        v /= 10;
    } while (v);
    for (size_t i = 0; i < n; i++) to[i] = d[n - 1 - i];
    return n;
}

static size_t put_i64(char* to, cx_i64 v) {
    if (v >= 0) return put_u64(to, (cx_u64)v);
    to[0] = '-';
    return 1 + put_u64(to + 1, 0 - (cx_u64)v);
}

#ifndef CX_STATICLIB
static size_t put_hex(char* to, cx_u64 v) {
    static const char digits[] = "0123456789abcdef";
    to[0] = '0';
    to[1] = 'x';
    size_t n = 2;
    int shift = 60;
    while (shift > 0 && !(v >> shift)) shift -= 4;
    for (; shift >= 0; shift -= 4) to[n++] = digits[(v >> shift) & 15];
    return n;
}
#endif

/* `while: TEXT V1 V2`, a line, with any control character in the text as a space. Uses nothing
 * but the stack, for a signal handler. */
void ctx_lines(void (*text)(const char*), const ctx_list* l) {
    for (cx_u32 i = 0; i < l->n; i++) {
        const ctx_frame* f = &l->f[i];
        char line[16 + CTX_TEXT + CTX_VALUES * 21];
        size_t n = 7;
        memcpy(line, "while: ", 7);
        for (cx_u32 k = 0; k < f->len && k < CTX_TEXT; k++) line[n++] = f->text[k] < 0x20 || f->text[k] == 0x7f ? ' ' : (char)f->text[k];
        for (cx_u32 k = 0; k < f->values && k < CTX_VALUES; k++) {
            if (n > 7) line[n++] = ' ';
            n += put_i64(line + n, f->value[k]);
        }
        line[n++] = '\n';
        line[n] = 0;
        text(line);
    }
    if (l->more) {
        char line[48];
        size_t n = 8;
        memcpy(line, "while: (", 8);
        n += put_u64(line + n, l->more);
        memcpy(line + n, " more)\n", 8);
        text(line);
    }
}

void cx_ctx_lines(void (*text)(const char*), const ctx_list* l) { ctx_lines(text, l); }
void cx_out_give_up(void) { flush_out_if_free(1); }

/* --- std.thread: a thread's name ----------------------------------------------------------- */

#if defined(_WIN32)
typedef HRESULT(WINAPI* describe_fn)(HANDLE, PCWSTR);
#endif

/* Gives the system this thread's name, the `n` bytes of `thread_name`, as far as it keeps them:
 * 15 bytes on Linux, 63 on macOS. Debuggers, `top -H` and profilers show it. A thread the system
 * starts has the name of the thread that started it until then, so a `parallel for` worker would
 * show as whichever thread ran the pool's first loop (CLX-658). */
static void name_system(size_t n) {
#if defined(_WIN32)
    (void)n;
    /* Windows 10 1607 and later. */
    static describe_fn describe;
    static int looked;
    if (!__atomic_load_n(&looked, __ATOMIC_ACQUIRE)) {
        HMODULE k = GetModuleHandleW(L"kernel32.dll");
        __atomic_store_n(&describe, k ? (describe_fn)(void*)GetProcAddress(k, "SetThreadDescription") : NULL, __ATOMIC_RELEASE);
        __atomic_store_n(&looked, 1, __ATOMIC_RELEASE);
    }
    describe_fn d = __atomic_load_n(&describe, __ATOMIC_ACQUIRE);
    wchar_t w[NAME_CAP];
    if (d && MultiByteToWideChar(CP_UTF8, 0, thread_name, -1, w, NAME_CAP) > 0) d(GetCurrentThread(), w);
#elif defined(__APPLE__)
    (void)n;
    pthread_setname_np(thread_name);
#elif defined(__linux__)
    char os[16];
    size_t k = n < 15 ? n : 15;
    while (k < n && k && (thread_name[k] & 0xC0) == 0x80) k--;
    memcpy(os, thread_name, k);
    os[k] = 0;
    pthread_setname_np(pthread_self(), os);
#else
    (void)n;
#endif
}

void name_default(const char* prefix, cx_u64 n) {
    size_t k = strlen(prefix);
    memcpy(thread_name, prefix, k);
    k += put_u64(thread_name + k, n);
    thread_name[k] = 0;
    name_system(k);
}

/* For calx_thread.c: a thread `Thread.spawn` started, the `n`th. */
void cx_thread_name_spawned(cx_u64 n) { name_default("thread ", n); }

/* Declared by std/thread.calx: the name a panic gives this thread, which debuggers and `top -H`
 * show too, as far as the system keeps: 15 bytes on Linux, 63 on macOS. */
void cx_thread_set_name(const cx_u8* p, cx_usize n) {
    if (par_depth) cx_panic_text("std.thread", "a thread can't be named inside a `parallel for`, whose iterations run on any thread");
    if (n >= NAME_CAP) {
        n = NAME_CAP - 1;
        while (n && (p[n] & 0xC0) == 0x80) n--;
    }
    if (n) memcpy(thread_name, p, n);
    thread_name[n] = 0;
    name_system(n);
}

/* Declared by std/thread.calx. */
const cx_u8* cx_thread_name(void) {
    if (par_depth) cx_panic_text("std.thread", "a thread's name can't be asked inside a `parallel for`, whose iterations run on any thread");
    return (const cx_u8*)thread_name;
}

cx_usize cx_thread_name_len(void) { return strlen(thread_name); }

/* --- a panic's text, as it's written --------------------------------------------------------
 * Kept for a static library's host (see "panics in a static library" below), and for a program's
 * hook (see "std.panic: a program's hook" below). Each part is cut short to fit. */


void cap_text(char* to, size_t cap, size_t* len, const void* p, size_t n) {
    if (*len + n >= cap) n = cap - 1 - *len;
    if (n) memcpy(to + *len, p, n);
    *len += n;
    to[*len] = 0;
}

void cap_clear_segs(panic_capture* c) {
    if (!c || !c->segs) return;
    for (cx_u32 i = 0; i < c->seg_count; i++) free(c->segs[i].frames);
    free(c->segs);
    c->segs = 0;
    c->seg_count = c->seg_cap = 0;
}

void cap_free(panic_capture* c) {
    if (!c) return;
    cap_clear_segs(c);
    free(c);
}

#define TRACE_SEG_LIMIT 64

void cap_add_frames(panic_capture* c, void* const* frames, cx_u32 count, int mode, int ending) {
    if (!c || !frames || !count || c->seg_count >= TRACE_SEG_LIMIT) return;
    if (count > TRACE_SEG_MAX) count = TRACE_SEG_MAX;
    if (c->seg_count == c->seg_cap) {
        cx_u32 cap = c->seg_cap ? c->seg_cap * 2 : 2;
        if (cap > TRACE_SEG_LIMIT) cap = TRACE_SEG_LIMIT;
        trace_seg* ns = (trace_seg*)realloc(c->segs, cap * sizeof *ns);
        if (!ns) return;
        c->segs = ns;
        c->seg_cap = cap;
    }
    void** copy = (void**)malloc(count * sizeof *copy);
    if (!copy) return;
    memcpy(copy, frames, count * sizeof *copy);
    c->segs[c->seg_count++] = (trace_seg){copy, count, mode, ending};
}

void cap_capture_trace(panic_capture* c, int mode, int ending) {
    void* frames[TRACE_SEG_MAX];
    int n = cx_trace_capture(frames, TRACE_SEG_MAX);
    if (n > 0) cap_add_frames(c, frames, (cx_u32)n, mode, ending);
}

_Thread_local cx_rt_sym_out_t sym_out;

void sym_emit(const char* s) {
    if (sym_out.buf) cap_text(sym_out.buf, sym_out.cap, sym_out.len, s, strlen(s));
}

void cap_symbolize(panic_capture* c) {
    if (!c || !c->seg_count) return;
    char* prev_buf = sym_out.buf;
    size_t prev_cap = sym_out.cap;
    size_t* prev_len = sym_out.len;
    sym_out.buf = c->trace;
    sym_out.cap = CAP_TRACE;
    sym_out.len = &c->trace_len;
    for (cx_u32 i = 0; i < c->seg_count; i++) {
        cx_trace_write_frames(sym_emit, c->segs[i].frames, (int)c->segs[i].count, c->segs[i].mode, c->segs[i].ending);
    }
    sym_out.buf = prev_buf;
    sym_out.cap = prev_cap;
    sym_out.len = prev_len;
    cap_clear_segs(c);
}

static int cap_write(const void* p, size_t n) {
    panic_capture* c = panic_cap;
    if (c->part == 2) cap_text(c->trace, CAP_TRACE, &c->trace_len, p, n);
    else if (c->part == 0) cap_text(c->message, CAP_MESSAGE, &c->message_len, p, n);
    return c->quiet;
}

/* A panic at `at`, about to be written on this thread. */
void cap_start(panic_capture* c, const char* at) {
    size_t n = 0;
    c->part = 0;
    c->quiet = 0;
    c->message_len = c->trace_len = 0;
    c->message[0] = c->trace[0] = 0;
    c->at[0] = 0;
    cap_text(c->at, CAP_AT, &n, at, strlen(at));
    n = 0;
    c->thread[0] = 0;
    cap_text(c->thread, NAME_CAP, &n, thread_name, strlen(thread_name));
    c->context.n = c->context.more = 0;
    c->segs = 0;
    c->seg_count = c->seg_cap = 0;
}

#ifdef CX_STATICLIB
CX_COLD void lib_give_up(const char* at, const char* why);
#endif

/* A new one, or null if there's no memory for it, which in a static library ends the process. */
panic_capture* cap_new(const char* at) {
    panic_capture* c = (panic_capture*)malloc(sizeof *c);
    if (!c) {
#ifdef CX_STATICLIB
        lib_give_up(at, "out of memory, as the library panicked");
#endif
        return 0;
    }
    cap_start(c, at);
#ifdef CX_STATICLIB
    c->quiet = 1;
#endif
    return c;
}

/* Collects this thread's context, into what's kept of the panic if anything is, and writes it. */
static void panic_context(void) {
    ctx_list local;
    ctx_list* l = panic_cap ? &panic_cap->context : &local;
    ctx_collect(l);
    ctx_lines(panic_text, l);
}

/* --- std.panic: a program's hook (CLX-534) --------------------------------------------------
 * `on_panic` starts a thread that waits for the program's first panic, with the hook it's given,
 * and the runtime a thread of its own for the deadline. Then:
 *
 * - The first panic on any thread is written as without a hook, and kept for the hook as it's
 *   written. The thread that panicked then wakes the hook's thread and stops for good: it doesn't
 *   return, unwind or exit, so nothing reads what it was in the middle of changing. The other
 *   threads go on, so the hook can wait for work they were given, such as a save.
 * - A panic on another thread after it is written, and that thread stops too. A panic in the hook
 *   ends the program at once.
 * - The hook ends the program, with 101 if it returns, or `exit`'s status. Returning from `main`
 *   on another thread waits for it. If it hasn't ended the program `hook_deadline_ms` after the
 *   first panic, the deadline's thread ends it then, with 101, whatever the hook is doing.
 * - SIGSEGV, SIGBUS, SIGILL, SIGFPE and SIGABRT, or on Windows an exception nothing handles and
 *   `abort`, go to the hook the same way, written with what's safe to call in a signal handler,
 *   but a stack that overflows is a panic, as it always is.
 *
 * Without a hook, nothing here runs. A static library has none: its host hears of its panics. */

#ifndef CX_STATICLIB
panic_capture hook_rec; /* the panic the hook is given */
static cx_u32 hook_deadline_ms;
int hook_ready;     /* set once `hook_rec` is whole */
static int hook_text_lock; /* held while a panic's text is written, so two don't mix */
/* How the panic this thread is writing goes, with a hook: 1 as without one, since the program is
 * already ending; 2 the one the hook is given; 3 one after it; 4 one that ends the program at once,
 * in the hook, or in another panic's text. */
_Thread_local int panic_how;
#ifdef _WIN32
static HANDLE hook_event, hook_deadline_event;
#else
static int hook_pipe[2] = {-1, -1}, hook_deadline_pipe[2] = {-1, -1};
#endif

/* Standard error, with only what a signal handler can call. */
static void raw_err(const char* s) {
    size_t n = strlen(s);
#ifdef _WIN32
    DWORD w;
    WriteFile(GetStdHandle(STD_ERROR_HANDLE), s, (DWORD)n, &w, NULL);
#else
    while (n) {
        ssize_t k = write(2, s, n);
        if (k < 0) {
            if (errno == EINTR) continue;
            return;
        }
        s += k;
        n -= (size_t)k;
    }
#endif
}

/* Wakes the hook's thread, or the deadline's. Safe in a signal handler. */
static void hook_poke(int deadline) {
#ifdef _WIN32
    SetEvent(deadline ? hook_deadline_event : hook_event);
#else
    char b = 1;
    while (write(deadline ? hook_deadline_pipe[1] : hook_pipe[1], &b, 1) < 0 && errno == EINTR) {
    }
#endif
}

static void hook_sleep_on(int deadline) {
#ifdef _WIN32
    WaitForSingleObject(deadline ? hook_deadline_event : hook_event, INFINITE);
#else
    char b;
    for (;;) {
        ssize_t r = read(deadline ? hook_deadline_pipe[0] : hook_pipe[0], &b, 1);
        if (r == 1) return;
        if (r < 0 && errno == EINTR) continue;
        park();
    }
#endif
}

#ifdef _WIN32
static DWORD WINAPI hook_deadline_main(LPVOID unused)
#else
static void* hook_deadline_main(void* unused)
#endif
{
    (void)unused;
    memcpy(thread_name, "panic deadline", 15);
    hook_sleep_on(1);
    cx_u32 ms = hook_deadline_ms;
#ifdef _WIN32
    Sleep(ms);
#else
    struct timespec t = {(time_t)(ms / 1000), (long)(ms % 1000) * 1000000L};
    while (nanosleep(&t, &t) < 0 && errno == EINTR) {
    }
#endif
    flush_out_if_free(1);
    char line[96];
    snprintf(line, sizeof line, "calx: the panic hook didn't end the program within %u ms\n", (unsigned)ms);
    raw_err(line);
#ifdef _WIN32
    TerminateProcess(GetCurrentProcess(), 101);
#endif
    _Exit(101);
}

static void hook_text_take(void) {
    while (__atomic_exchange_n(&hook_text_lock, 1, __ATOMIC_ACQUIRE)) {
#ifdef _WIN32
        SwitchToThread();
#else
        sched_yield();
#endif
    }
}

static void hook_text_give(void) { __atomic_store_n(&hook_text_lock, 0, __ATOMIC_RELEASE); }

/* How a panic on this thread goes, as it starts, in a program with a hook (see `panic_how`). */
int hook_claim(void) {
    if (panic_how || hook_thread) return 4;
    if (__atomic_load_n(&exit_taken, __ATOMIC_ACQUIRE)) return 1;
    hook_text_take();
    if (__atomic_exchange_n(&hook_fired, 1, __ATOMIC_ACQ_REL)) return 3;
    hook_poke(1); /* the deadline counts from here */
    return 2;
}

/* A panic outside a `parallel for`'s chunk, in a program with a hook, as it starts. */
static void hook_panic_begin(const char* at) {
    int how = hook_claim();
    if (panic_how) panic_cap = 0; /* a panic in another's text: that one isn't kept */
    panic_how = how;
    if (how == 1) take_exit();
    if (how == 2) {
        cap_start(&hook_rec, at);
        panic_cap = &hook_rec;
    }
}

/* Its end, once its text is written: the first goes to the hook, and the thread stops. */
CX_COLD void hook_panic_end(void) {
    int how = panic_how;
    panic_cap = 0;
    if (how == 4) {
        if (hook_thread) take_exit_as(0);
        flush_out();
        fflush(stderr);
        end_now(101);
    }
    hook_text_give();
    if (how == 2) {
        __atomic_store_n(&hook_ready, 1, __ATOMIC_RELEASE);
        hook_poke(0);
    }
    park();
}

static void fault_trace(const char* s) {
    raw_err(s);
    cap_text(hook_rec.trace, CAP_TRACE, &hook_rec.trace_len, s, strlen(s));
}

/* A fault, or `abort`, said as `what`, in a program with a hook: as a panic, written with what a
 * signal handler can call, and the thread stops here. Returns only if the program was already
 * ending, to be left to the system as without a hook. */
static __attribute__((cold)) void hook_fault(const char* what) {
    if (hook_thread || panic_how) {
        raw_err("panic at <signal>: ");
        raw_err(what);
        raw_err("\n");
        end_now(101);
    }
    if (__atomic_load_n(&exit_taken, __ATOMIC_ACQUIRE)) return;
    if (__atomic_exchange_n(&hook_fired, 1, __ATOMIC_ACQ_REL)) {
        panic_how = 3;
        raw_err("panic at <signal>: ");
        raw_err(what);
        raw_err("\n");
        park();
    }
    panic_how = 2;
    hook_poke(1);
    cap_start(&hook_rec, "<signal>");
    cap_text(hook_rec.message, CAP_MESSAGE, &hook_rec.message_len, what, strlen(what));
    ctx_collect(&hook_rec.context);
    raw_err("panic at <signal>: ");
    raw_err(what);
    raw_err("\n");
    ctx_lines(raw_err, &hook_rec.context);
    /* The trace reads the line tables, which isn't safe here: if it hangs, the deadline ends the
     * program, without the hook. */
    hook_rec.part = 2;
    cx_trace_write(fault_trace, 0, 0);
    __atomic_store_n(&hook_ready, 1, __ATOMIC_RELEASE);
    hook_poke(0);
    park();
}

static void fault_what(char* to, const char* name, const char* what, int has_at, cx_u64 at) {
    size_t n = strlen(name), k = strlen(what);
    memcpy(to, name, n);
    memcpy(to + n, ", ", 2);
    n += 2;
    memcpy(to + n, what, k);
    n += k;
    if (has_at) {
        memcpy(to + n, " at ", 4);
        n += 4;
        n += put_hex(to + n, at);
    }
    to[n] = 0;
}

#ifdef _WIN32
static LONG WINAPI hook_filter(EXCEPTION_POINTERS* e) {
    EXCEPTION_RECORD* r = e->ExceptionRecord;
    char what[128];
    cx_u64 pc = (cx_u64)(uintptr_t)r->ExceptionAddress;
    cx_u64 data = r->NumberParameters >= 2 ? (cx_u64)r->ExceptionInformation[1] : pc;
    switch (r->ExceptionCode) {
    case EXCEPTION_ACCESS_VIOLATION: fault_what(what, "EXCEPTION_ACCESS_VIOLATION", "a bad memory access", 1, data); break;
    case EXCEPTION_IN_PAGE_ERROR: fault_what(what, "EXCEPTION_IN_PAGE_ERROR", "a bad memory access", 1, data); break;
    case EXCEPTION_ILLEGAL_INSTRUCTION: fault_what(what, "EXCEPTION_ILLEGAL_INSTRUCTION", "an illegal instruction", 1, pc); break;
    case EXCEPTION_PRIV_INSTRUCTION: fault_what(what, "EXCEPTION_PRIV_INSTRUCTION", "an illegal instruction", 1, pc); break;
    case EXCEPTION_INT_DIVIDE_BY_ZERO: fault_what(what, "EXCEPTION_INT_DIVIDE_BY_ZERO", "an arithmetic fault", 1, pc); break;
    case EXCEPTION_INT_OVERFLOW: fault_what(what, "EXCEPTION_INT_OVERFLOW", "an arithmetic fault", 1, pc); break;
    default: {
        char name[24];
        memcpy(name, "exception ", 10);
        name[10 + put_hex(name + 10, (cx_u64)r->ExceptionCode)] = 0;
        fault_what(what, name, "a fault", 1, pc);
    }
    }
    hook_fault(what);
    return EXCEPTION_CONTINUE_SEARCH;
}

static void hook_abort(int sig) {
    (void)sig;
    hook_fault("SIGABRT, the program aborted");
}
#else
static void fatal_signal(int sig, siginfo_t* info) {
    char what[128];
    int has_at = info && info->si_code > 0;
    cx_u64 at = info ? (cx_u64)(uintptr_t)info->si_addr : 0;
    switch (sig) {
    case SIGSEGV: fault_what(what, "SIGSEGV", "a bad memory access", has_at, at); break;
    case SIGBUS: fault_what(what, "SIGBUS", "a bad memory access", has_at, at); break;
    case SIGILL: fault_what(what, "SIGILL", "an illegal instruction", has_at, at); break;
    case SIGFPE: fault_what(what, "SIGFPE", "an arithmetic fault", has_at, at); break;
    default: fault_what(what, "SIGABRT", "the program aborted", 0, 0); break;
    }
    hook_fault(what);
}

static void hook_signal(int sig, siginfo_t* info, void* context) {
    (void)context;
    fatal_signal(sig, info);
    /* The program was ending already: as without a hook. */
    signal(sig, SIG_DFL);
    raise(sig);
}

static int pipe_cloexec(int fds[2]) {
    if (pipe(fds)) return -1;
    fcntl(fds[0], F_SETFD, FD_CLOEXEC);
    fcntl(fds[1], F_SETFD, FD_CLOEXEC);
    return 0;
}
#endif
#endif

/* Declared by std/panic.calx: the program's hook is coming, with `deadline_ms` to end the program
 * from its first panic on. */
void cx_panic_hook_arm(cx_u32 deadline_ms) {
    cx_test_dirty();
#ifdef CX_STATICLIB
    (void)deadline_ms;
    cx_panic_text("std.panic", "a static library's panics go to its host, through `calx_on_panic`, so it can't have `on_panic`");
#else
    if (__atomic_load_n(&hook_armed, __ATOMIC_ACQUIRE)) cx_panic_text("std.panic", "`on_panic` was called before, and a program has one hook");
    hook_deadline_ms = deadline_ms;
#ifdef _WIN32
    hook_event = CreateEventW(NULL, TRUE, FALSE, NULL);
    hook_deadline_event = CreateEventW(NULL, TRUE, FALSE, NULL);
    if (!hook_event || !hook_deadline_event) cx_panic_text("std.panic", "can't make the hook's events");
    HANDLE t;
    if (cx_os_thread(&t, hook_deadline_main, NULL)) cx_panic_text("std.panic", "can't start the hook's deadline thread");
    CloseHandle(t);
    SetUnhandledExceptionFilter(hook_filter);
    _set_abort_behavior(0, _WRITE_ABORT_MSG | _CALL_REPORTFAULT);
    signal(SIGABRT, hook_abort);
#else
    if (pipe_cloexec(hook_pipe) || pipe_cloexec(hook_deadline_pipe)) cx_panic_text("std.panic", "can't make the hook's pipes");
    pthread_t t;
    if (cx_os_thread(&t, hook_deadline_main, NULL)) cx_panic_text("std.panic", "can't start the hook's deadline thread");
    pthread_detach(t);
    /* SIGSEGV and SIGBUS go to the stack overflow's handler, which passes on what isn't one, and so
     * does SIGILL where a look's walk can end in one. C code may have taken that since the start. */
    struct sigaction a;
    memset(&a, 0, sizeof a);
    a.sa_sigaction = hook_signal;
    a.sa_flags = SA_SIGINFO | SA_ONSTACK;
    sigemptyset(&a.sa_mask);
    sigaction(SIGFPE, &a, NULL);
    sigaction(SIGABRT, &a, NULL);
#ifdef CX_WALK_ILL
    a.sa_sigaction = overflow_handler;
#endif
    sigaction(SIGILL, &a, NULL);
#endif
    __atomic_store_n(&hook_armed, 1, __ATOMIC_RELEASE);
#endif
}

/* Declared by std/panic.calx, on the hook's thread: waits for the program's first panic, and
 * gives true then, or false if the program is ending without one. */
cx_bool cx_panic_hook_wait(void) {
#ifdef CX_STATICLIB
    return 0;
#else
    hook_thread = 1;
    memcpy(thread_name, "panic hook", 11);
    hook_sleep_on(0);
    return __atomic_load_n(&hook_ready, __ATOMIC_ACQUIRE) != 0;
#endif
}

/* Declared by std/panic.calx: the hook has returned, so the program ends, as after a panic. */
void cx_panic_hook_done(void) {
#ifndef CX_STATICLIB
    take_exit_as(0);
#endif
    flush_out();
    fflush(stderr);
    end_now(101);
}

/* For a debug build's leak check, as the program ends without a panic: the hook's thread, if it's
 * the only one `Thread.spawn` started that's running, is told to end, and dropped what it holds. */
#ifdef CX_DEBUG
static void hook_dismiss(void) {
#ifndef CX_STATICLIB
    if (!__atomic_load_n(&hook_armed, __ATOMIC_ACQUIRE) || __atomic_load_n(&hook_fired, __ATOMIC_ACQUIRE)) return;
    if (__atomic_load_n(&services_live, __ATOMIC_ACQUIRE) != 1) return;
    hook_poke(0);
    for (int i = 0; i < 2000 && __atomic_load_n(&services_live, __ATOMIC_ACQUIRE); i++) cx_thread_sleep(1000000);
#endif
}
#endif

/* Declared by std/panic.calx: the panic the hook is given, by `part`: 0 its message, 1 where it
 * was, 2 its trace, 3 the thread's name. */
const cx_u8* cx_panic_got(cx_u32 part) {
#ifdef CX_STATICLIB
    (void)part;
    return (const cx_u8*)"";
#else
    switch (part) {
    case 0: return (const cx_u8*)hook_rec.message;
    case 1: return (const cx_u8*)hook_rec.at;
    case 2: return (const cx_u8*)hook_rec.trace;
    default: return (const cx_u8*)hook_rec.thread;
    }
#endif
}

cx_usize cx_panic_got_len(cx_u32 part) { return strlen((const char*)cx_panic_got(part)); }

/* The panic `isolate` last caught on this thread (see "catching panics" below). */
const ctx_list* catch_context(void);

/* Declared by std/panic.calx: a frame of context, the `i`th from the innermost, of `src`: 0 this
 * thread's now, 1 the panic the hook is given, 2 the panic `isolate` last caught on this thread. */
static const ctx_frame* ctx_get(cx_u32 src, cx_usize i, cx_usize* count, cx_usize* more) {
    if (src == 2) {
        const ctx_list* l = catch_context();
        if (count) *count = l ? l->n : 0;
        if (more) *more = l ? l->more : 0;
        return l && i < l->n ? &l->f[i] : 0;
    }
#ifndef CX_STATICLIB
    if (src == 1) {
        const ctx_list* l = &hook_rec.context;
        if (count) *count = l->n;
        if (more) *more = l->more;
        return i < l->n ? &l->f[i] : 0;
    }
#endif
    (void)src;
    return ctx_walk(i, count, more);
}

cx_usize cx_panic_context_count(cx_u32 src) {
    cx_usize n;
    ctx_get(src, 0, &n, 0);
    return n;
}

cx_usize cx_panic_context_more(cx_u32 src) {
    cx_usize n;
    ctx_get(src, 0, 0, &n);
    return n;
}

const cx_u8* cx_panic_context_text(cx_u32 src, cx_usize i) { return ctx_get(src, i, 0, 0)->text; }

cx_usize cx_panic_context_text_len(cx_u32 src, cx_usize i) { return ctx_get(src, i, 0, 0)->len; }

cx_u32 cx_panic_context_values(cx_u32 src, cx_usize i) {
    cx_u32 n = ctx_get(src, i, 0, 0)->values;
    return n < CTX_VALUES ? n : CTX_VALUES;
}

cx_i64 cx_panic_context_value(cx_u32 src, cx_usize i, cx_u32 k) { return ctx_get(src, i, 0, 0)->value[k]; }

/* --- panics --------------------------------------------------------------------------------
 * The message goes through the print functions' path, so inside a `parallel for` it's kept
 * with the rest of its chunk's output. */

CX_COLD void par_panicked(void);

void lib_panic_begin(const char* at);
CX_COLD void lib_finish(void);
void lib_trace_begin(void);
int catch_takes(void);
int catch_here(void);
CX_COLD void catch_fatal_end(void);
/* A panic that `isolate` would catch but can't, as its text is written: it ends the program. */
static _Thread_local int catch_fatal;

void cx_panic_begin(const char* at) {
#ifdef CX_STATICLIB
    /* A static library's host hears of the panic, and its process goes on. */
    lib_panic_begin(at);
    return;
#endif
    if (catch_takes()) {
        /* Inside `isolate`, the text is kept for the error it gives, and not written. With one of
         * the runtime's locks held, the lock would stay held, so the panic ends the program,
         * written from what was kept, which takes no lock. */
        if (cx_crit_depth) catch_fatal = 1;
        lib_panic_begin(at);
        return;
    }
    fmt_to = 0;
    cx_fuel = CX_FUEL_NONE;
    fuel_given = -1;
    cx_stack_floor = 0;
#ifndef CX_STATICLIB
    int hooked = __atomic_load_n(&hook_armed, __ATOMIC_ACQUIRE);
#endif
    /* Outside a chunk, this thread ends the program, unless another is already ending it, or the
     * program has a hook, which ends it. */
    if (!par_buffered) {
#ifndef CX_STATICLIB
        if (hooked) hook_panic_begin(at);
        else take_exit();
#endif
        flush_out();
    }
#ifndef CX_STATICLIB
    /* In a chunk, the text is kept for the hook in case it's the panic the loop reports. */
    else if (hooked && !panic_cap) {
        panic_cap = cap_new(at);
    }
#endif
    to_stderr = 1;
    if (panic_cap) panic_cap->part = 1;
    panic_text("panic at ");
    panic_text(at);
    panic_text(": ");
    if (panic_cap) panic_cap->part = 0;
}

void cx_panic_end(void) {
    if (panic_cap) panic_cap->part = 1;
    if (panic_cap && panic_cap->quiet) {
        /* Caught, by `isolate` or a static library's host: where it is when `isolate` is in the
         * same chunk of a `parallel for`, or outside one; otherwise the chunk's loop gives it to
         * its owner first. */
        int here = !par_buffered || catch_here();
        panic_context();
        lib_trace_begin();
        if (catch_fatal) {
            cx_trace_write(panic_text, 0, 0);
            catch_fatal_end();
        }
        cap_capture_trace(panic_cap, here ? 0 : 1, 0);
        if (!here) par_panicked();
        lib_finish();
    }
    panic_text("\n");
    panic_context();
    if (panic_cap) panic_cap->part = 2;
    cx_trace_write(panic_text, par_buffered ? 1 : 0, 0);
    if (par_buffered) par_panicked();
    fflush(stderr);
#ifndef CX_STATICLIB
    if (panic_how > 1) hook_panic_end();
#endif
    exit(101);
}

void cx_panic_index(cx_usize index, cx_usize length, const char* at) {
    char text[96];
    cx_panic_begin(at);
    snprintf(text, sizeof text, "index %llu is out of bounds for length %llu", (unsigned long long)index,
             (unsigned long long)length);
    panic_text(text);
    cx_panic_end();
}

void cx_panic_slice(cx_str s, cx_usize lo, cx_usize hi, cx_bool inclusive, const char* at) {
    char text[160];
    cx_usize end = hi + (inclusive ? 1 : 0);
    const char* dots = inclusive ? "..=" : "..";
    unsigned long long a = (unsigned long long)lo, b = (unsigned long long)hi, n = (unsigned long long)s.len;
    cx_panic_begin(at);
    if (end > s.len || end < hi) {
        snprintf(text, sizeof text, "the range %llu%s%llu is out of bounds for text of length %llu", a, dots, b, n);
    } else if (lo > end) {
        snprintf(text, sizeof text, "the range %llu%s%llu starts after it ends", a, dots, b);
    } else {
        cx_usize inside = cx_utf8_starts_at(s, lo) ? end : lo;
        snprintf(text, sizeof text, "the range %llu%s%llu cuts a rune apart: byte %llu is inside one, in text of length %llu", a,
                 dots, b, (unsigned long long)inside, n);
    }
    panic_text(text);
    cx_panic_end();
}

void cx_panic_elements(cx_usize lo, cx_usize hi, cx_bool inclusive, cx_usize length, const char* at) {
    char text[128];
    cx_usize end = hi + (inclusive ? 1 : 0);
    const char* dots = inclusive ? "..=" : "..";
    unsigned long long a = (unsigned long long)lo, b = (unsigned long long)hi;
    cx_panic_begin(at);
    if (end > length || end < hi) {
        snprintf(text, sizeof text, "the range %llu%s%llu is out of bounds for length %llu", a, dots, b, (unsigned long long)length);
    } else {
        snprintf(text, sizeof text, "the range %llu%s%llu starts after it ends", a, dots, b);
    }
    panic_text(text);
    cx_panic_end();
}

void cx_panic_div_zero(const char* at) {
    cx_panic_begin(at);
    panic_text("division by zero");
    cx_panic_end();
}

void cx_panic_capacity_held(void) {
    CX_CRIT_ENTER();
    cx_panic_capacity();
}

void cx_panic_capacity(void) {
    cx_panic_begin("<memory>");
    panic_text("out of memory");
    cx_panic_end();
}

/* A plugin's heap is full (calx_alloc.c, CLX-74). */
CX_COLD void cx_panic_plugin_full(cx_usize limit);
void cx_panic_plugin_full(cx_usize limit) {
    char text[96];
    snprintf(text, sizeof text, "the plugin's heap is full: it holds %llu MiB", (unsigned long long)(limit >> 20));
    cx_panic_begin("<memory>");
    panic_text(text);
    cx_panic_end();
}

/* --- tick budgets (CLX-6) ------------------------------------------------------------------
 * A build with `--fuel` counts a tick down from `cx_fuel` at the end of each pass of a loop and at
 * the start of each function, so code that runs for good, a loop that never ends or calls that
 * never stop, runs out. Without a budget, `cx_fuel` starts at the largest `i64`, which no program
 * counts down to. A host gives a thread a budget with `cx_fuel_set`, or a plugin's call one with
 * `cx_plugin_call`, and running out panics at `<budget>`, which the plugin's call catches. */

/* Building a caught Panic or Stop can itself panic, for example on a full plugin heap.
 * Keep the first balance until either the builder returns or the next catch restores it. */
void cx_fuel_disarm(void) {
    if (!fuel_disarmed) {
        fuel_saved = cx_fuel;
        fuel_disarmed = 1;
    }
    cx_fuel = CX_FUEL_NONE;
}

void cx_fuel_restore(void) {
    if (fuel_disarmed) {
        cx_fuel = fuel_saved;
        fuel_disarmed = 0;
    }
}

/* The next look at the host's flag, counted from the fuel there is now: after a look, and wherever
 * the fuel changes other than by ticks. */
void poll_later(void) { cx_plugin_poll_at = cx_fuel > CX_POLL_TICKS ? cx_fuel - CX_POLL_TICKS : 0; }

void cx_fuel_set(cx_i64 fuel) {
    cx_fuel = fuel < 0 ? CX_FUEL_NONE : fuel;
    poll_later();
    fuel_given = fuel < 0 ? -1 : fuel;
}

cx_i64 cx_fuel_left(void) {
    if (fuel_given < 0) return -1;
    return cx_fuel < 0 ? 0 : cx_fuel;
}

static CX_COLD void fuel_trap(const char* text) {
    cx_fuel = 0;
    fuel_ran_out = 1;
    cx_panic_begin("<budget>");
    panic_text(text);
    cx_panic_end();
}

static CX_COLD void plugin_interrupted(void) {
    if (fuel_disarmed) return;
    if (plugin_poll_result) *plugin_poll_result = cx_plugin_poll_count;
#ifdef CX_PLUGIN
    if (plugin_interrupt_timing && !cx_plugin_poll_target)
        plugin_interrupt_timing[0] = cx_clock_ns();
#endif
    fuel_trap("the host interrupted the plugin");
}

void cx_plugin_poll(void) {
    poll_later();
    cx_u64 poll = ++cx_plugin_poll_count;
    if (cx_plugin_poll_target) {
        if (poll == cx_plugin_poll_target) plugin_interrupted();
    } else if (cx_plugin_interrupt && __atomic_load_n(cx_plugin_interrupt, __ATOMIC_RELAXED)) {
        plugin_interrupted();
    }
}

/* A tick that took `cx_fuel` below `cx_plugin_poll_at`. */
void cx_plugin_ticked(void) {
    if (cx_fuel < 0) cx_fuel_out();
    else cx_plugin_poll();
}

/* The `n` ticks of a loop, when they're more than there are, or a look is due among them. */
void cx_plugin_charged(cx_u64 n) {
    if (n > (cx_u64)cx_fuel) {
        cx_fuel_out();
        return;
    }
    cx_fuel -= (cx_i64)n;
    cx_plugin_poll();
}

void cx_fuel_out(void) {
    if (fuel_given < 0) {
        /* No budget is set: a charged loop of more than `i64::MAX` turns, or a program whose
         * counter reached 0, refills and goes on. */
        cx_fuel = CX_FUEL_NONE;
        poll_later();
        return;
    }
    char text[96];
    snprintf(text, sizeof text, "the code ran past its budget of %lld ticks", (long long)fuel_given);
    /* Mark the budget spent before `cx_panic_begin`, so `lib_panic_begin` saves 0 for `isolate`
     * to restore and disarms fuel (as the uncaught path does) while the panic is written. */
    fuel_trap(text);
}

/* The stack a plugin's call leaves for the runtime's C with `--plugin-stack` or `--fuel`
 * (CLX-74): more than the panic itself takes, and on Windows more than the end the system holds
 * back for it. */
#define CX_PLUGIN_STACK_ROOM ((cx_usize)512 << 10)

_Thread_local cx_usize cx_stack_floor;

void cx_stack_out(void) {
    cx_panic_text("<stack>", "the calls went deeper than a plugin's call can, within 512 KiB of the end of the thread's "
                             "stack");
}

/* The lowest address of this thread's stack, or 0 where it isn't known. */
cx_usize stack_end(void) {
#ifdef _WIN32
    ULONG_PTR low = 0, high = 0;
    GetCurrentThreadStackLimits(&low, &high);
    return (cx_usize)low;
#else
    return (cx_usize)stack_low;
#endif
}

void cx_panic_order(const char* at) {
    cx_panic_begin(at);
    panic_text("`sort` found an `Order` that contradicts itself, such as one where a < b and b < a");
    cx_panic_end();
}

void cx_panic_insert(cx_usize index, cx_usize length, const char* at) {
    char text[96];
    cx_panic_begin(at);
    snprintf(text, sizeof text, "can't insert at index %llu in a list of length %llu", (unsigned long long)index,
             (unsigned long long)length);
    panic_text(text);
    cx_panic_end();
}

void cx_panic_truncate(cx_usize n, cx_usize length, const char* at) {
    char text[112];
    cx_panic_begin(at);
    snprintf(text, sizeof text, "truncating to %llu bytes cuts a rune apart: byte %llu is inside one, in text of length %llu",
             (unsigned long long)n, (unsigned long long)n, (unsigned long long)length);
    panic_text(text);
    cx_panic_end();
}

void cx_panic_set_len(cx_usize length, cx_usize capacity, const char* at) {
    char text[96];
    cx_panic_begin(at);
    snprintf(text, sizeof text, "can't set the length to %llu in a list with capacity %llu", (unsigned long long)length,
             (unsigned long long)capacity);
    panic_text(text);
    cx_panic_end();
}

void cx_panic_unwrap(const char* at) {
    cx_panic_begin(at);
    panic_text("unwrapped `none` with `!`");
    cx_panic_end();
}

void cx_panic_unwrap_err(const char* at) {
    cx_panic_begin(at);
    panic_text("unwrapped an error with `!`");
    cx_panic_end();
}

void cx_panic_key(const char* at) {
    cx_panic_begin(at);
    panic_text("the key isn't in the map; add it with `insert`");
    cx_panic_end();
}

void cx_print_handle(cx_handle h) {
    write_bytes("Handle(", 7);
    cx_print_u64(h.index);
    write_bytes(", ", 2);
    cx_print_u64(h.gen);
    write_bytes(")", 1);
}

void cx_panic_handle(cx_handle h, const char* at) {
    char text[128];
    cx_panic_begin(at);
    snprintf(text, sizeof text, "the slot map has no value for Handle(%u, %u): it was removed, or the handle is another map's",
             (unsigned)h.index, (unsigned)h.gen);
    panic_text(text);
    cx_panic_end();
}

void cx_panic_marks(cx_usize marks, cx_usize length, const char* at) {
    char text[112];
    cx_panic_begin(at);
    snprintf(text, sizeof text, "`remove_marked` needs a mark for each element: %llu marks for %llu elements",
             (unsigned long long)marks, (unsigned long long)length);
    panic_text(text);
    cx_panic_end();
}

void cx_panic_key_marks(cx_usize marks, cx_usize keys, const char* at) {
    char text[112];
    cx_panic_begin(at);
    snprintf(text, sizeof text, "`remove_marked` needs a mark for each key: %llu marks for %llu keys", (unsigned long long)marks,
             (unsigned long long)keys);
    panic_text(text);
    cx_panic_end();
}

void cx_panic_range(const char* at) {
    cx_panic_begin(at);
    panic_text("the range ends before it starts");
    cx_panic_end();
}

void cx_panic_load_factor(const char* at) {
    cx_panic_begin(at);
    panic_text("the load factor must be greater than 0 and less than 1");
    cx_panic_end();
}

void cx_panic_table_size(const char* at) {
    cx_panic_begin(at);
    panic_text("more keys than fastutil's tables hold, which is 2^30 slots at the load factor");
    cx_panic_end();
}

/* --- hashing and tables (D94) ---------------------------------------------------------------- */

static cx_u64 read_u64(const cx_u8* p) {
    cx_u64 v;
    memcpy(&v, p, 8);
    return v;
}
static cx_u64 read_u32(const cx_u8* p) {
    cx_u32 v;
    memcpy(&v, p, 4);
    return v;
}

/* 16 bytes at a time, each pair of words folded into the state. The last 16, or the whole of a
 * shorter text, are read as two words that may overlap, so no byte is read twice in a way that
 * depends on where the text sits in memory. Reads are little-endian on every target Calx has. */
cx_u64 cx_hash_bytes(const cx_u8* p, cx_usize n) {
    cx_u64 h = CX_HASH_SEED ^ ((cx_u64)n * CX_HASH_MUL);
    cx_u64 a, b;
    if (n <= 16) {
        if (n >= 8) {
            a = read_u64(p);
            b = read_u64(p + n - 8);
        } else if (n >= 4) {
            a = read_u32(p);
            b = read_u32(p + n - 4);
        } else if (n > 0) {
            a = ((cx_u64)p[0] << 16) | ((cx_u64)p[n >> 1] << 8) | p[n - 1];
            b = 0;
        } else {
            a = b = 0;
        }
    } else {
        while (n > 16) {
            h = cx_hash_mix(read_u64(p) ^ 0xA0761D6478BD642Full, read_u64(p + 8) ^ h);
            p += 16;
            n -= 16;
        }
        a = read_u64(p + n - 16);
        b = read_u64(p + n - 8);
    }
    return cx_hash_mix(a ^ 0xE7037ED1A0B428DBull, b ^ h);
}

const cx_u8 cx_table_empty[CX_GROUP] = {
    CX_CTRL_EMPTY, CX_CTRL_EMPTY, CX_CTRL_EMPTY, CX_CTRL_EMPTY, CX_CTRL_EMPTY, CX_CTRL_EMPTY, CX_CTRL_EMPTY, CX_CTRL_EMPTY,
    CX_CTRL_EMPTY, CX_CTRL_EMPTY, CX_CTRL_EMPTY, CX_CTRL_EMPTY, CX_CTRL_EMPTY, CX_CTRL_EMPTY, CX_CTRL_EMPTY, CX_CTRL_EMPTY,
};

cx_usize cx_table_buckets_for(cx_usize n) {
    if (n < 4) return 4;
    if (n < 8) return 8;
    if (n > ((cx_usize)-1 >> 4)) cx_panic_capacity();
    cx_usize want = n * 8 / 7 + 1, b = 16;
    while (b < want) b *= 2;
    return b;
}

/* A table's slots, rounded up to a group so the control bytes after them start on one, then its
 * control bytes and their copy, then what else it keeps. */
static cx_usize table_slot_bytes(cx_usize buckets, cx_usize size) { return (buckets * size + 15) & ~(cx_usize)15; }

cx_u8* cx_table_alloc(cx_usize buckets, cx_usize size, cx_usize extra) {
    if (buckets > ((cx_usize)-1 >> 2) / (size + 1) || extra > ((cx_usize)-1 >> 2)) cx_panic_capacity();
    cx_usize bytes = table_slot_bytes(buckets, size);
    cx_u8* ctrl = (cx_u8*)cx_alloc(bytes + buckets + CX_GROUP + extra) + bytes;
    memset(ctrl, CX_CTRL_EMPTY, buckets + CX_GROUP);
    return ctrl;
}

void cx_table_free(cx_u8* ctrl, cx_usize buckets, cx_usize size, cx_usize extra) {
    cx_usize bytes = table_slot_bytes(buckets, size);
    cx_free(ctrl - bytes, bytes + buckets + CX_GROUP + extra);
}

