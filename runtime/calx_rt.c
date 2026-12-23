/* The Calx runtime's compiled part. The driver builds this once per target and build mode and
 * links it into every program. */
#ifndef _WIN32
#define _GNU_SOURCE /* sched_getaffinity */
#endif
#include "calx_rt.h"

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
#define WIN32_LEAN_AND_MEAN
#include <windows.h>
#include <psapi.h> /* K32GetProcessMemoryInfo, which kernel32 has */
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
#include <sys/syscall.h>
#if defined(__aarch64__)
#include <sys/auxv.h>
#endif
#endif
#endif

/* --- output ------------------------------------------------------------------------------- */

/* Standard output's buffer belongs to the main thread, and to the threads `Thread.spawn` starts
 * (D121), which take a lock once there are any. Inside a `parallel for`, every thread writes to
 * the buffer of the chunk it's running instead (see "parallel for" below). */
static unsigned char out_buf[1 << 16];
static size_t out_len;
static _Thread_local int to_stderr; /* while `eprint` or a panic message is being written */
static _Thread_local cx_String* fmt_to; /* while a string is being interpolated */

static _Thread_local int par_buffered; /* output goes to the running chunk's buffer */
static _Thread_local int par_depth;    /* inside a `parallel for`, even one run on this thread alone */
static void par_write(int stream, const void* p, size_t n);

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
extern _Thread_local void* cx_ph_cur;
#ifdef CX_PLUGIN
extern _Thread_local cx_u64 cx_ph_owner;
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
static _Thread_local const cx_u32* cx_plugin_interrupt;
static _Thread_local cx_u64 cx_plugin_poll_count;
static _Thread_local cx_u64 cx_plugin_poll_target;
static _Thread_local cx_u64* plugin_poll_result;
static _Thread_local cx_u64* host_poll_position;
static _Thread_local cx_u64* host_interrupt_timing;
#ifdef CX_PLUGIN
static _Thread_local cx_u64* plugin_interrupt_timing;
#endif
static _Thread_local cx_i64 fuel_given = -1;
#ifdef CX_PLUGIN
/* Ticks withheld by tighter plugin-local calls, relative to the bound export. */
static _Thread_local cx_i64 fuel_reserved;
#endif
static _Thread_local int fuel_ran_out;
static _Thread_local int fuel_disarmed;
static _Thread_local cx_i64 fuel_saved;
/* This thread holds `out_mutex`, so a panic that ends the program can't write standard output. */
static _Thread_local int out_held;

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

static int flush_out(void) {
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

static void out_bytes(const void* p, size_t n) {
    if (n == 0) return; /* an empty string's pointer can be null, which memcpy can't take */
    if (__atomic_load_n(&out_gone, __ATOMIC_RELAXED)) return;
    int l = out_lock();
    if (n > sizeof out_buf - out_len) {
        flush_locked();
        if (n > sizeof out_buf) {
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
static void err_bytes(const void* p, size_t n) {
    int l = out_lock();
    fwrite(p, 1, n, stderr);
    out_unlock(l);
}

/* A panic's text as it's written, kept for a static library's host, or for a program's panic hook
 * (see "std.panic" and "panics in a static library" below). */
typedef struct panic_capture panic_capture;
static _Thread_local panic_capture* panic_cap;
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

static void term_end(int flush);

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
static int hook_armed;
#endif
static _Thread_local int hook_thread;

/* The thread's name, which a panic gives the hook: "main", "thread 3" for the third `Thread.spawn`
 * started, "worker 2" for a `parallel for`'s, or what std.thread's `set_name` gave it. Empty on a
 * thread C started. */
#define NAME_CAP CX_NAME_CAP
static _Thread_local char thread_name[NAME_CAP];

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
    term_end(1);
    void (*service)(int, int) = __atomic_load_n(&cx_signal_at_exit, __ATOMIC_ACQUIRE);
    if (service) service(normal, exit_status);
}

static void take_exit(void) { take_exit_as(0); }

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
static _Thread_local int par_service;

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

/* A call that goes past the end of the stack panics, as any other bug does, with the message and
 * the trace. The panic runs on stack kept for it: on Windows the end of the thread's own, which
 * `SetThreadStackGuarantee` holds back until the stack overflows, and elsewhere a stack of its
 * own the signal is taken on. Both are this big, room for the trace to read the line tables. */
#define CX_PANIC_STACK ((cx_usize)256 << 10)

CX_COLD void cx_panic_text(const char* at, const char* message);

static CX_COLD void overflow_panic(void) {
    cx_panic_text("<stack>", "the calls went deeper than the thread's 8 MiB stack holds");
}

/* Whether `isolate` can catch a stack that overflowed at the instruction `pc` (see "catching
 * panics" below). */
static void catch_overflow(uintptr_t pc, void* context);
#ifdef __APPLE__
static int catch_return(void* context);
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
#else
    (void)u;
    return 0;
#endif
}

uintptr_t cx_signal_pc(void* context) { return fault_pc(context); }

static void overflow_handler(int sig, siginfo_t* info, void* context) {
#ifndef __APPLE__
    /* A look at a stack read memory that isn't there (calx_stacks.c). */
    if (cx_fault_to && info->si_code > 0) {
        sigjmp_buf* to = (sigjmp_buf*)cx_fault_to;
        cx_fault_to = 0;
        siglongjmp(*to, 1);
    }
#endif
    uintptr_t at = (uintptr_t)info->si_addr, low = stack_low;
    if (info->si_code > 0 && low && at < low + 4096 && low - at <= ((uintptr_t)2 << 20)) {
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
static __attribute__((noreturn)) void end_now(int status) {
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
} os_start;

static DWORD WINAPI os_thread_main(LPVOID p) {
    os_start* s = (os_start*)p;
    overflow_thread_begin();
    thread_join_list(&s->rec);
    DWORD r = s->run(s->arg);
    thread_leave_list();
    overflow_thread_end();
    free(s);
    return r;
}

static int start_thread(HANDLE* thread, LPTHREAD_START_ROUTINE run, void* arg, int hidden) {
    os_start* s = (os_start*)malloc(sizeof *s);
    if (!s) return ERROR_NOT_ENOUGH_MEMORY;
    s->run = run;
    s->arg = arg;
    s->rec.hidden = hidden;
    *thread = CreateThread(NULL, CX_THREAD_STACK, os_thread_main, s, STACK_SIZE_PARAM_IS_A_RESERVATION, NULL);
    if (*thread) return 0;
    free(s);
    return (int)GetLastError();
}

int cx_os_thread(HANDLE* thread, LPTHREAD_START_ROUTINE run, void* arg) { return start_thread(thread, run, arg, 0); }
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

static void* os_thread_main(void* p) {
    os_start* s = (os_start*)p;
    void* r;
    overflow_thread_begin();
    thread_join_list(&s->rec);
    pthread_cleanup_push(os_thread_end, s);
    r = s->run(s->arg);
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
static void panic_text(const char* s) { write_bytes(s, strlen(s)); }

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
static int test_in_fd = -1;
static int test_out_fd = -1;
static cx_usize test_live_before = 0;
static cx_u64 test_t0_ns = 0;
static int test_dirty_flag = 0;

void cx_test_dirty(void) { __atomic_store_n(&test_dirty_flag, 1, __ATOMIC_RELAXED); }

static cx_u64 test_monotonic_ns(void) {
#if defined(_WIN32)
    return 0;
#else
    struct timespec ts;
    clock_gettime(CLOCK_MONOTONIC, &ts);
    return (cx_u64)ts.tv_sec * 1000000000ull + (cx_u64)ts.tv_nsec;
#endif
}

cx_i64 cx_test_start(int argc, char** argv) {
    cx_start(argc, argv);
#if !defined(_WIN32)
    static const char wflag[] = "--calx-test-worker=";
    const cx_usize wn = sizeof wflag - 1;
    if (arg_count >= 2 && args[1].len > wn && memcmp(args[1].ptr, wflag, wn) == 0) {
        int rfd = 0, wfd = 0;
        cx_usize i = wn;
        int ok = 1;
        if (i >= args[1].len || args[1].ptr[i] < '0' || args[1].ptr[i] > '9') ok = 0;
        while (ok && i < args[1].len && args[1].ptr[i] >= '0' && args[1].ptr[i] <= '9') {
            rfd = rfd * 10 + (args[1].ptr[i++] - '0');
            if (rfd > 100000) ok = 0;
        }
        if (ok && (i >= args[1].len || args[1].ptr[i++] != ',')) ok = 0;
        if (ok && (i >= args[1].len || args[1].ptr[i] < '0' || args[1].ptr[i] > '9')) ok = 0;
        while (ok && i < args[1].len && args[1].ptr[i] >= '0' && args[1].ptr[i] <= '9') {
            wfd = wfd * 10 + (args[1].ptr[i++] - '0');
            if (wfd > 100000) ok = 0;
        }
        if (ok && i == args[1].len) {
            test_in_fd = rfd;
            test_out_fd = wfd;
            memmove(&args[1], &args[2], (arg_count - 2) * sizeof(arg_text));
            arg_count--;
            return -2;
        }
    }
#endif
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
    return which;
}

cx_i64 cx_test_worker_next(void) {
#if defined(_WIN32)
    return -1;
#else
    if (test_in_fd < 0) return -1;
    cx_i64 idx = -1;
    char* p = (char*)&idx;
    size_t got = 0;
    while (got < sizeof idx) {
        ssize_t n = read(test_in_fd, p + got, sizeof idx - got);
        if (n < 0) {
            if (errno == EINTR) continue;
            return -1;
        }
        if (n == 0) return -1;
        got += (size_t)n;
    }
    __atomic_store_n(&test_dirty_flag, 0, __ATOMIC_RELAXED);
    exit_status = 0;
    test_live_before = cx_alloc_live();
    test_t0_ns = test_monotonic_ns();
    return idx;
#endif
}

int cx_test_worker_done(int status) {
#if defined(_WIN32)
    (void)status;
    return 1;
#else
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
    while (sent < sizeof rep) {
        ssize_t n = write(test_out_fd, p + sent, sizeof rep - sent);
        if (n < 0) {
            if (errno == EINTR) continue;
            return 1;
        }
        sent += (size_t)n;
    }
    return recycle;
#endif
}

/* Declared by std/env.calx. Argument 0 is the program's name. */
cx_usize cx_arg_count(void) { return arg_count; }
const cx_u8* cx_arg(cx_usize i) { return args[i].ptr; }
cx_usize cx_arg_len(cx_usize i) { return args[i].len; }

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

#ifdef _WIN32
static cx_u64 counter_hz;
#endif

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

/* 1 once a program has started here: a Calx library loaded into another program never does. */
int cx_is_program;

/* 0 before the runtime starts, 1 while it runs, 2 once a static library's host has ended it, and
 * 3 once a panic in a static library has stopped it (see "C calling in" below). */
static int rt_state;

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

static CX_COLD void refuse_call(const char* name, int state) {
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

static int init_lock;

#ifdef CX_STATICLIB
/* Each time `calx_init` starts the library counts one more run, from 1, and the last run that
 * has stopped, by a panic or `calx_shutdown`, is `lib_stopped`. A thread works for the run it
 * started in, or for the one whose `@export_c` function it's in, and a thread of a run that has
 * stopped is told so (CLX-407). */
static cx_u32 lib_runs, lib_stopped;
static _Thread_local cx_u32 lib_my_run;
/* Set once the library has panicked, after which the memory the panic left can't be told from a
 * leak. */
static int lib_ever_panicked;
/* Set by calx_thread.c once a thread has waited on a queue, or a `Global` has been used: wakes
 * every thread waiting on a queue or for a `Global`'s value, so a thread of a run that has
 * stopped sees it has. */
void (*cx_staticlib_wake)(void);
static void lib_tell_threads(void) {
    __atomic_store_n(&lib_stopped, __atomic_load_n(&lib_runs, __ATOMIC_ACQUIRE), __ATOMIC_SEQ_CST);
    /* After the store, so a thread about to wait either sees it or is woken (see calx_thread.c). */
    void (*wake)(void) = __atomic_load_n(&cx_staticlib_wake, __ATOMIC_SEQ_CST);
    if (wake) wake();
}
static void lib_forget_panic(void);
#endif
/* Set once `isolate` has caught a panic, after which what the code inside it made, and leaves
 * allocated, can't be told from a leak (CLX-535). */
static int catch_ever;

#ifdef CX_DEBUG
/* For a debug build's leak check as the runtime ends: the blocks still allocated, or 0 when they
 * can't be told from a leak. A thread `Thread.spawn` started that's still running owns what it
 * holds, and stops where it is, and once `isolate` has caught a panic, what the code inside made
 * is left allocated (CLX-535). Whether a thread is running is read before the blocks are
 * counted: a thread frees what it holds before it stops counting as running, so once none is,
 * what's counted is what's left. Counted first, the blocks of a thread that ended between the two
 * were taken for a leak, and the report of where each was allocated found none left (CLX-488). */
static cx_usize leak_count(void) {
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
 * still waiting on a queue are woken, and told the library has stopped. A debug build then
 * checks that everything Calx allocated was freed, as a program's end does, and gives 102 if not,
 * having said so; otherwise it gives 0. After a panic it gives 101, as a program that panicked
 * ends with, and doesn't check (CLX-407). */
CX_EXPORT_C int calx_shutdown(void) {
    int state = __atomic_load_n(&rt_state, __ATOMIC_ACQUIRE);
    if (state != 1 && state != 3) return 0;
#ifdef CX_STATICLIB
    lib_tell_threads();
#endif
    /* After its threads are told, so none puts a value back once the cells are emptied. */
    globals_end();
    __atomic_store_n(&rt_state, 2, __ATOMIC_RELEASE);
    flush_out();
    term_end(1);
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
static void term_end(int flush) {
    if (!__atomic_load_n(&term_armed, __ATOMIC_ACQUIRE)) return;
    if (__atomic_exchange_n(&term_ended, 1, __ATOMIC_ACQ_REL)) return;
    int which = __atomic_load_n(&term_text_in_use, __ATOMIC_ACQUIRE);
    cx_usize n = term_text_len[which];
    if (flush) {
        int l = out_lock();
        flush_locked();
        if (n) {
            fwrite(term_text[which], 1, n, stdout);
            fflush(stdout);
        }
        out_unlock(l);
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
    term_end(0);
    return FALSE;
}
#else
/* The handler is reset to the system's as it's entered, and the signal is blocked until it
 * returns, so raising it again ends the program as it would have. */
static void term_signal(int sig) {
    term_end(0);
    raise(sig);
}
#endif

static void term_arm(void) {
    if (__atomic_exchange_n(&term_armed, 1, __ATOMIC_ACQ_REL)) return;
#ifdef _WIN32
    SetConsoleCtrlHandler(term_control, TRUE);
#else
    /* Only where the program, or what started it, hasn't set its own. */
    static const int signals[] = {SIGINT, SIGTERM, SIGHUP, SIGQUIT};
    for (size_t i = 0; i < sizeof signals / sizeof signals[0]; i++) {
        struct sigaction was;
        if (sigaction(signals[i], NULL, &was) != 0 || (was.sa_flags & SA_SIGINFO) || was.sa_handler != SIG_DFL) continue;
        struct sigaction a;
        memset(&a, 0, sizeof a);
        a.sa_handler = term_signal;
        a.sa_flags = SA_RESETHAND;
        sigemptyset(&a.sa_mask);
        sigaction(signals[i], &a, NULL);
    }
#endif
}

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
    if (par_depth || h == NULL || h == INVALID_HANDLE_VALUE || !GetConsoleMode(h, &mode)) return cx_in_read(p, n);
    if (out_len) flush_out();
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

/* Ends the program now with `code`, as returning from `main` does but for the leak check: the
 * terminal is put back, then what was printed is written. Inside a `parallel for`, which
 * iteration got here first would depend on timing, so that's a panic. */
void cx_process_exit(cx_u8 code) {
    if (par_depth) {
        cx_panic_begin("<exit>");
        panic_text("can't exit inside a `parallel for`");
        cx_panic_end();
    }
    exit_status = code;
    take_exit_as(1);
    flush_out();
    fflush(stderr);
    end_now(code);
}

/* --- std.thread: sleeping ------------------------------------------------------------------ */

/* Waits `ns` nanoseconds, or a little more: Windows rounds up to its timer's milliseconds. */
void cx_thread_sleep(cx_u64 ns) {
#ifdef _WIN32
    cx_u64 ms = ns / 1000000 + (ns % 1000000 != 0);
    while (ms) {
        DWORD now = ms > 0xFFFFFFF0u ? 0xFFFFFFF0u : (DWORD)ms;
        Sleep(now);
        ms -= now;
    }
#else
    struct timespec left = { (time_t)(ns / 1000000000u), (long)(ns % 1000000000u) };
    while (nanosleep(&left, &left) != 0 && errno == EINTR) {
    }
#endif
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

/* --- arenas (D114) --------------------------------------------------------------------------- */

#define CX_ARENA_FIRST ((cx_usize)8192)

cx_Arena cx_arena_new(cx_usize first) {
    cx_Arena a;
    a.s = (cx_arena_state*)cx_alloc(sizeof(cx_arena_state));
    memset(a.s, 0, sizeof(cx_arena_state));
    if (first > (cx_usize)-1 / 4) cx_panic_capacity();
    a.s->first = (first ? first : CX_ARENA_FIRST) + sizeof(cx_arena_chunk);
    return a;
}

static cx_u8* cx_arena_data(cx_arena_chunk* c) { return (cx_u8*)(c + 1); }

static void cx_arena_free_chunks(cx_arena_chunk* c) {
    while (c) {
        cx_arena_chunk* prev = c->prev;
        cx_free(c, c->size);
        c = prev;
    }
}

static void cx_arena_start(cx_arena_state* s, cx_arena_chunk* c) {
    s->chunk = c;
    s->top = cx_arena_data(c);
    s->end = (cx_u8*)c + c->size;
}

void cx_drop_Arena(cx_Arena* a) {
    if (!a->s) return;
    cx_arena_free_chunks(a->s->chunk);
    cx_free(a->s, sizeof(cx_arena_state));
}

cx_Arena cx_copy_Arena(const cx_Arena* a) { return cx_arena_new(a->s->first - sizeof(cx_arena_chunk)); }

void cx_arena_reset(cx_Arena* a) {
    cx_arena_state* s = a->s;
    cx_arena_chunk* c = s->chunk;
    if (!c) return;
    if (c->prev) {
        cx_usize total = 0;
        for (cx_arena_chunk* x = c; x; x = x->prev) total += x->size;
        cx_arena_free_chunks(c);
        c = (cx_arena_chunk*)cx_alloc(total);
        c->prev = NULL;
        c->size = total;
    }
    cx_arena_start(s, c);
    s->full = 0;
#ifdef CX_DEBUG
    /* Nothing can see the memory now, so a compiler bug that let something keep it shows up. */
    memset(s->top, 0xA5, (cx_usize)(s->end - s->top));
#endif
}

cx_usize cx_arena_used(const cx_Arena* a) {
    const cx_arena_state* s = a->s;
    return s->chunk ? s->full + (cx_usize)(s->top - cx_arena_data(s->chunk)) : 0;
}

/* `bytes` from a new chunk, at least twice the size of the last: the newest has no room. */
void* cx_arena_more(cx_arena_state* s, void* ptr, cx_usize len, cx_usize bytes, cx_usize size, cx_usize align) {
    cx_usize want = s->chunk ? s->chunk->size * 2 : s->first;
    if (bytes > (cx_usize)-1 / 4) cx_panic_capacity();
    cx_usize need = sizeof(cx_arena_chunk) + bytes + align;
    if (want < need) want = need;
    cx_arena_chunk* c = (cx_arena_chunk*)cx_alloc(want);
    c->prev = s->chunk;
    c->size = want;
    if (s->chunk) s->full += (cx_usize)(s->top - cx_arena_data(s->chunk));
    cx_arena_start(s, c);
    cx_usize pad = (cx_usize)(-(uintptr_t)s->top & (align - 1));
    cx_u8* q = s->top + pad;
    s->top = q + bytes;
    if (len) memcpy(q, ptr, len * size);
    return q;
}

__attribute__((noinline)) cx_u8* cx_string_grow_to(cx_u8* ptr, cx_usize* cap, cx_usize len, cx_usize extra) {
    if (extra > (cx_usize)-1 / 2 - len) cx_panic_capacity();
    cx_usize need = len + extra, old = *cap;
    if (old == 0) {
        /* Not owned yet: copy the literal's bytes into a buffer of its own. */
        if (need == 0) return ptr;
        cx_usize n = need < 16 ? 16 : need;
        cx_u8* p = (cx_u8*)cx_alloc(n);
        if (len) memcpy(p, ptr, len);
        *cap = n;
        return p;
    }
    if (need <= old) return ptr;
    cx_usize n = old * 2;
    if (n < need) n = need;
    *cap = n;
    return (cx_u8*)cx_realloc_keep(ptr, old, n, len);
}

void cx_string_reserve(cx_String* s, cx_usize extra) {
    cx_usize cap = s->cap;
    s->ptr = cx_string_grow_to(s->ptr, &cap, s->len, extra);
    s->cap = cap;
}

__attribute__((noinline)) cx_u8* cx_string_push_rune_to(cx_u8* ptr, cx_usize* cap, cx_usize* len, cx_rune c) {
    cx_u8 b[4];
    cx_usize n = utf8_put(b, c), at = *len;
    if (at + n > *cap) ptr = cx_string_grow_to(ptr, cap, at, n);
    memcpy(ptr + at, b, n);
    *len = at + n;
    return ptr;
}

/* A copy owns its bytes, except that a literal's copy is the literal again. */
cx_String cx_copy_String(const cx_String* s) {
    if (s->cap == 0) return *s;
    cx_String r = {0, 0, 0};
    if (s->len == 0) return r;
    r.ptr = (cx_u8*)cx_alloc(s->len);
    memcpy(r.ptr, s->ptr, s->len);
    r.len = r.cap = s->len;
    return r;
}

cx_String cx_string_from(cx_str s) {
    cx_String r = {0, 0, 0};
    cx_string_push_bytes(&r, s.ptr, s.len);
    return r;
}

/* A long key takes the string's buffer, cut to the text's length so the key knows its size, or a
 * copy of bytes the string doesn't own: a literal's, an interned string's or a view's (CLX-316). */
cx_skey cx_skey_long(cx_String s) {
    if (s.len >> 56) cx_panic_capacity();
    cx_skey k;
    if ((cx_isize)s.cap > 0) {
        k.h.ptr = s.cap == s.len ? s.ptr : (cx_u8*)cx_realloc(s.ptr, s.cap, s.len);
    } else {
        k.h.ptr = (cx_u8*)cx_alloc(s.len);
        memcpy(k.h.ptr, s.ptr, s.len);
    }
    k.h.len = s.len;
    return k;
}

/* `s.interned()` (CLX-202): a string that shares one copy of its text with every other interned
 * string of that text, as a literal's string shares the literal. Its capacity is 0, so dropping it
 * frees nothing, a copy of it shares it, and a push copies the bytes first. The copies are never
 * freed, so only names are kept: up to INTERN_LONGEST bytes, INTERN_MOST of them and INTERN_BYTES
 * in all. Past those, it's an ordinary copy.
 *
 * Each name is kept in a chunk after a byte with its length, from malloc, since the chunks and the
 * table outlive the program's values and a debug build counts what's left of those. A table
 * behind a lock finds them, and
 * each thread keeps the last name it was given at each of INTERN_CACHE places, a fixed array so a
 * thread that ends leaves nothing behind. A parse that interns each tag takes the lock only for a
 * name it hasn't met. */
#define INTERN_LONGEST 64
#define INTERN_MOST 65536u
#define INTERN_BYTES ((cx_usize)1 << 20)
#define INTERN_CHUNK ((cx_usize)16384)
#define INTERN_CACHE 128u

static const cx_u8** intern_table; /* a power of two, at most half full, of the names' bytes */
static cx_usize intern_mask, intern_count, intern_bytes;
static cx_u8* intern_room;
static cx_usize intern_left;
static _Thread_local const cx_u8* intern_cache[INTERN_CACHE];
#ifdef _WIN32
static SRWLOCK intern_mutex = SRWLOCK_INIT;
#else
static pthread_mutex_t intern_mutex = PTHREAD_MUTEX_INITIALIZER;
#endif

static int intern_same(const cx_u8* p, cx_str s) { return p[-1] == s.len && cx_str_eq((cx_str){p, s.len}, s); }

/* The kept copy of `s`, hashed `h`, adding it if there's room, or 0. Called with the lock held. */
static const cx_u8* intern_find(cx_str s, cx_u64 h) {
    if (intern_table) {
        for (cx_usize i = (cx_usize)h & intern_mask;; i = (i + 1) & intern_mask) {
            const cx_u8* p = intern_table[i];
            if (!p) break;
            if (intern_same(p, s)) return p;
        }
    }
    if (intern_count >= INTERN_MOST || intern_bytes + s.len + 1 > INTERN_BYTES) return 0;
    if (!intern_table || (intern_count + 1) * 2 > intern_mask + 1) {
        cx_usize size = intern_table ? (intern_mask + 1) * 2 : 256;
        const cx_u8** t = (const cx_u8**)calloc(size, sizeof(*t));
        if (!t) return 0;
        for (cx_usize j = 0; intern_table && j <= intern_mask; j++) {
            const cx_u8* p = intern_table[j];
            if (!p) continue;
            cx_usize i = (cx_usize)cx_hash_bytes(p, p[-1]) & (size - 1);
            while (t[i]) i = (i + 1) & (size - 1);
            t[i] = p;
        }
        free((void*)intern_table);
        intern_table = t;
        intern_mask = size - 1;
    }
    if (intern_left < s.len + 1) {
        cx_u8* room = (cx_u8*)malloc(INTERN_CHUNK);
        if (!room) return 0;
        intern_room = room;
        intern_left = INTERN_CHUNK;
    }
    cx_u8* p = intern_room + 1;
    p[-1] = (cx_u8)s.len;
    memcpy(p, s.ptr, s.len);
    intern_room += s.len + 1;
    intern_left -= s.len + 1;
    intern_bytes += s.len + 1;
    cx_usize i = (cx_usize)h & intern_mask;
    while (intern_table[i]) i = (i + 1) & intern_mask;
    intern_table[i] = p;
    intern_count++;
    return p;
}

cx_String cx_string_interned(cx_str s) {
    if (s.len == 0 || s.len > INTERN_LONGEST) return cx_string_from(s);
    cx_u64 h = cx_hash_bytes(s.ptr, s.len);
    const cx_u8** slot = &intern_cache[(h >> 32) & (INTERN_CACHE - 1)];
    const cx_u8* p = *slot;
    if (!p || !intern_same(p, s)) {
#ifdef _WIN32
        AcquireSRWLockExclusive(&intern_mutex);
        p = intern_find(s, h);
        ReleaseSRWLockExclusive(&intern_mutex);
#else
        pthread_mutex_lock(&intern_mutex);
        p = intern_find(s, h);
        pthread_mutex_unlock(&intern_mutex);
#endif
        if (!p) return cx_string_from(s);
        *slot = p;
    }
    cx_String r = {(cx_u8*)p, s.len, 0};
    return r;
}

/* How many of the `n` bytes at `p` come before the first that's `limit` or more: 16 at a time
 * with SSE2, which every x86-64 has, or NEON, which every Arm64 has. NEON's largest byte across
 * the 16 says whether they're all below; only then are they narrowed to 4 bits a byte, as
 * cx_find2 does, to find which (CLX-281). std.unicode skips text that can't change with it. */
cx_usize cx_bytes_below(const cx_u8* p, cx_usize n, cx_u8 limit) {
    cx_usize i = 0;
    if (limit == 0) return 0;
#if defined(__SSE2__)
    __m128i top = _mm_set1_epi8((char)(limit - 1));
    while (n - i >= 16) {
        __m128i v = _mm_loadu_si128((const __m128i*)(p + i));
        int below = _mm_movemask_epi8(_mm_cmpeq_epi8(_mm_max_epu8(v, top), top));
        if (below != 0xFFFF) return i + (cx_usize)__builtin_ctz(~below & 0xFFFF);
        i += 16;
    }
#elif defined(__aarch64__) || defined(_M_ARM64)
    while (n - i >= 16) {
        uint8x16_t v = vld1q_u8(p + i);
        if (vmaxvq_u8(v) >= limit) {
            uint8x8_t at = vshrn_n_u16(vreinterpretq_u16_u8(vcgeq_u8(v, vdupq_n_u8(limit))), 4);
            return i + (cx_usize)(__builtin_ctzll(vget_lane_u64(vreinterpret_u64_u8(at), 0)) >> 2);
        }
        i += 16;
    }
#endif
    while (i < n && p[i] < limit) i++;
    return i;
}

cx_bool cx_utf8_valid(const cx_u8* p, cx_usize n) {
    cx_usize i = 0;
    while (i < n) {
        /* Eight ASCII bytes at a time, and after eight, 64 at a time while they last, as eight
         * words or'd together, which clang makes two AVX2 or four SSE2 loads and one test. Most
         * text read is ASCII, and eight bytes a step took 8% of reading and taking apart an
         * access log (CLX-309). Text that's mostly not ASCII only tries the eight. */
        if (n - i >= 8) {
            cx_u64 w;
            memcpy(&w, p + i, 8);
            if (!(w & 0x8080808080808080ull)) {
                i += 8;
                while (n - i >= 64) {
                    cx_u64 b[8];
                    memcpy(b, p + i, 64);
                    if ((b[0] | b[1] | b[2] | b[3] | b[4] | b[5] | b[6] | b[7]) & 0x8080808080808080ull) break;
                    i += 64;
                }
                continue;
            }
        }
        cx_u8 c = p[i];
        if (c < 0x80) {
            i++;
            continue;
        }
        cx_usize len;
        cx_u32 cp, min;
        if (c >= 0xC2 && c <= 0xDF) {
            len = 2, cp = c & 0x1F, min = 0x80;
        } else if ((c & 0xF0) == 0xE0) {
            len = 3, cp = c & 0x0F, min = 0x800;
        } else if (c >= 0xF0 && c <= 0xF4) {
            len = 4, cp = c & 0x07, min = 0x10000;
        } else {
            return 0;
        }
        if (n - i < len) return 0;
        for (cx_usize k = 1; k < len; k++) {
            if ((p[i + k] & 0xC0) != 0x80) return 0;
            cp = cp << 6 | (p[i + k] & 0x3F);
        }
        if (cp < min || cp > 0x10FFFF || (cp >= 0xD800 && cp <= 0xDFFF)) return 0;
        i += len;
    }
    return 1;
}

/* Java's String.hashCode: h = 31 * h + c over the UTF-16 units, wrapping as an `int` does. Eight
 * ASCII bytes at a time are one step, h * 31^8 plus each byte times its power, which leaves one
 * multiply on the chain where the plain loop has eight. */
cx_i32 cx_str_java_hash(cx_str s) {
    const cx_u8* p = s.ptr;
    cx_usize n = s.len, i = 0;
    cx_u32 h = 0;
    const cx_u32 p1 = 31u, p2 = p1 * 31u, p3 = p2 * 31u, p4 = p3 * 31u, p5 = p4 * 31u, p6 = p5 * 31u,
                 p7 = p6 * 31u, p8 = p7 * 31u;
    while (i + 8 <= n) {
        cx_u64 w;
        __builtin_memcpy(&w, p + i, 8);
        if (__builtin_expect((w & 0x8080808080808080ull) != 0, 0)) break;
        h = h * p8 + p[i] * p7 + p[i + 1] * p6 + p[i + 2] * p5 + p[i + 3] * p4 + p[i + 4] * p3 + p[i + 5] * p2 +
            p[i + 6] * p1 + p[i + 7];
        i += 8;
    }
    while (i < n) {
        cx_u8 b = p[i];
        if (__builtin_expect(b < 0x80, 1)) {
            h = h * 31u + b;
            i++;
            continue;
        }
        cx_rune r = cx_utf8_next(p, &i);
        if (r < 0x10000) {
            h = h * 31u + r;
        } else {
            r -= 0x10000;
            h = h * 31u + (0xD800u | (r >> 10));
            h = h * 31u + (0xDC00u | (r & 0x3FFu));
        }
    }
    return (cx_i32)h;
}

/* Java's String.length(): a unit for each rune, and two for one past U+FFFF, which is the one whose
 * first byte is 0xF0 or more. */
cx_usize cx_str_utf16_len(cx_str s) {
    cx_usize n = 0;
    for (cx_usize i = 0; i < s.len; i++) {
        cx_u8 b = s.ptr[i];
        n += (b & 0xC0) != 0x80;
        n += b >= 0xF0;
    }
    return n;
}

/* --- parsing ------------------------------------------------------------------------------- */

/* The digits after an optional sign, up to `limit`. */
static cx_bool parse_digits(const cx_u8* p, cx_usize n, cx_u64 limit, cx_u64* out) {
    if (n == 0) return 0;
    cx_u64 v = 0;
    for (cx_usize i = 0; i < n; i++) {
        unsigned d = (unsigned)p[i] - '0';
        if (d > 9) return 0;
        if (d > limit || v > (limit - d) / 10) return 0;
        v = v * 10 + d;
    }
    *out = v;
    return 1;
}

cx_bool cx_parse_i64(cx_str s, cx_i64 lo, cx_i64 hi, cx_i64* out) {
    *out = 0;
    if (s.len == 0) return 0;
    int neg = s.ptr[0] == '-';
    cx_usize skip = neg || s.ptr[0] == '+';
    cx_u64 v;
    if (!parse_digits(s.ptr + skip, s.len - skip, neg ? (cx_u64)0 - (cx_u64)lo : (cx_u64)hi, &v)) return 0;
    *out = neg ? (cx_i64)((cx_u64)0 - v) : (cx_i64)v;
    return 1;
}

cx_bool cx_parse_u64(cx_str s, cx_u64 hi, cx_u64* out) {
    *out = 0;
    if (s.len == 0 || s.ptr[0] == '-') return 0;
    cx_usize skip = s.ptr[0] == '+';
    return parse_digits(s.ptr + skip, s.len - skip, hi, out);
}

/* The digits in base `radix`, from 2 to 36, after an optional sign, up to `limit`: `0` to `9`,
 * then letters in either case, as Java's `Character.digit` takes ASCII. */
static cx_bool parse_radix_digits(const cx_u8* p, cx_usize n, cx_u32 radix, cx_u64 limit, cx_u64* out) {
    if (n == 0) return 0;
    cx_u64 v = 0;
    for (cx_usize i = 0; i < n; i++) {
        unsigned b = p[i], d = b - '0';
        if (d > 9) d = (b | 0x20) - 'a' < 26 ? (b | 0x20) - 'a' + 10 : 99;
        if (d >= radix) return 0;
        if (d > limit || v > (limit - d) / radix) return 0;
        v = v * radix + d;
    }
    *out = v;
    return 1;
}

cx_bool cx_parse_i64_radix(cx_str s, cx_u32 radix, cx_i64 lo, cx_i64 hi, cx_i64* out) {
    *out = 0;
    if (s.len == 0) return 0;
    int neg = s.ptr[0] == '-';
    cx_usize skip = neg || s.ptr[0] == '+';
    cx_u64 v;
    if (!parse_radix_digits(s.ptr + skip, s.len - skip, radix, neg ? (cx_u64)0 - (cx_u64)lo : (cx_u64)hi, &v)) return 0;
    *out = neg ? (cx_i64)((cx_u64)0 - v) : (cx_i64)v;
    return 1;
}

cx_bool cx_parse_u64_radix(cx_str s, cx_u32 radix, cx_u64 hi, cx_u64* out) {
    *out = 0;
    if (s.len == 0 || s.ptr[0] == '-') return 0;
    cx_usize skip = s.ptr[0] == '+';
    return parse_radix_digits(s.ptr + skip, s.len - skip, radix, hi, out);
}

void cx_panic_radix(cx_u32 radix, const char* at) {
    char text[64];
    cx_panic_begin(at);
    snprintf(text, sizeof text, "a radix is from 2 to 36, not %u", (unsigned)radix);
    panic_text(text);
    cx_panic_end();
}

cx_bool cx_str_contains(cx_str hay, cx_str needle) { return cx_str_find(hay, needle) != CX_NOT_FOUND; }

/* How often a byte turns up in text, roughly, from 0 for the rarest: spaces and lowercase letters
 * most, in English's order, then line ends and common punctuation, digits, capitals, bytes of
 * UTF-8, other punctuation, and control bytes least. */
static int byte_commonness(cx_u8 b) {
    /* a to z, 250 for `e` down by 3 a place in "etaoinsrhldcumfpgwybvkxjqz". */
    static const cx_u8 letters[26] = {244, 193, 217, 220, 250, 208, 202, 226, 238, 181, 187, 223, 211,
                                      235, 241, 205, 178, 229, 232, 247, 214, 190, 199, 184, 196, 175};
    if (b == ' ') return 255;
    if (b >= 'a' && b <= 'z') return letters[b - 'a'];
    if (b == '\n' || b == '.' || b == ',') return 170;
    if (b >= '0' && b <= '9') return 150 - (b - '0');
    if (b >= 'A' && b <= 'Z') return 120;
    if (b == '\t' || b == '\r') return 110;
    if (b >= 0x80) return b >= 0xC0 ? 90 : 100;
    if (b < 0x20 || b == 0x7F) return 5;
    return 80;
}

/* Where `needle` first is in the `len` bytes at `hay`. See `cx_bytes_find_rare`. */
cx_usize cx_bytes_find(const cx_u8* hay, cx_usize len, const cx_u8* needle, cx_usize n) {
    return cx_bytes_find_rare(hay, len, needle, n, cx_bytes_rare(needle, n));
}

/* Which two of the `n` bytes at `needle` are likely the rarest in text, for `cx_bytes_find_rare`:
 * the rarest's place, and the next's shifted up 16 bits, both among the first 65536. */
cx_usize cx_bytes_rare(const cx_u8* needle, cx_usize n) {
    cx_usize m = n < 65536 ? n : 65536;
    cx_usize k1 = 0, k2 = 0;
    int b1 = 1000, b2 = 1000;
    for (cx_usize i = 0; i < m; i++) {
        int c = byte_commonness(needle[i]);
        if (c < b1) {
            k2 = k1;
            b2 = b1;
            k1 = i;
            b1 = c;
        } else if (c < b2) {
            k2 = i;
            b2 = c;
        }
    }
    if (m > 1 && k2 == k1) k2 = k1 == 0 ? 1 : 0;
    return k1 | (k2 << 16);
}

/* Whether the `n` bytes at `s` are the needle's. A short needle is compared a byte at a time,
 * which beats calling `memcmp` for the few bytes there are. */
static inline int bytes_same(const cx_u8* s, const cx_u8* needle, cx_usize n) {
    if (n <= 32) {
        cx_usize j = 0;
        while (j < n && s[j] == needle[j]) j++;
        return j == n;
    }
    return memcmp(s, needle, n) == 0;
}

/* `cx_bytes_find`, given what `cx_bytes_rare` says of the needle, for a search that looks for the
 * same needle again and again. With SIMD, each step tests 32 places the needle could start, or
 * 16, for both of its rarest bytes at once, and only where both are there is the rest compared:
 * that's rarely, even when each byte alone is common. Without it, `memchr` finds the rarest.
 *
 * FIND_MASK gives a step's comparison as a mask, of type find_m, with one bit for each byte that
 * matched; FIND_AT is the first one's place in the step, and FIND_ALL the mask of every byte. x86
 * has a bit a byte. Arm64 has no such instruction, so NEON narrows each 16 bits to 8, leaving four
 * bits a byte, of which the mask keeps the top one (CLX-281). */
#if defined(__AVX2__)
typedef char find_v __attribute__((vector_size(32), aligned(1)));
typedef cx_u32 find_m;
#define FIND_STEP 32
#define FIND_MASK(v) ((cx_u32)__builtin_ia32_pmovmskb256(v))
#define FIND_AT(m) ((cx_usize)__builtin_ctz(m))
#define FIND_ALL 0xFFFFFFFFu
#elif defined(__SSE2__)
typedef char find_v __attribute__((vector_size(16), aligned(1)));
typedef cx_u32 find_m;
#define FIND_STEP 16
#define FIND_MASK(v) ((cx_u32)__builtin_ia32_pmovmskb128(v))
#define FIND_AT(m) ((cx_usize)__builtin_ctz(m))
#define FIND_ALL 0xFFFFu
#elif defined(__aarch64__) || defined(_M_ARM64)
typedef char find_v __attribute__((vector_size(16), aligned(1)));
typedef cx_u64 find_m;
#define FIND_STEP 16
static inline find_m find_mask_neon(find_v v) {
    uint8x8_t nibbles = vshrn_n_u16(vreinterpretq_u16_u8((uint8x16_t)v), 4);
    return vget_lane_u64(vreinterpret_u64_u8(nibbles), 0) & 0x8888888888888888ull;
}
#define FIND_MASK(v) find_mask_neon(v)
#define FIND_AT(m) ((cx_usize)(__builtin_ctzll(m) >> 2))
#define FIND_ALL 0x8888888888888888ull
#endif
cx_usize cx_bytes_find_rare(const cx_u8* hay, cx_usize len, const cx_u8* needle, cx_usize n, cx_usize k) {
    if (n == 0) return 0;
    if (n > len) return CX_NOT_FOUND;
    if (n == 1) {
        const cx_u8* q = (const cx_u8*)memchr(hay, needle[0], (size_t)len);
        return q ? (cx_usize)(q - hay) : CX_NOT_FOUND;
    }
    cx_usize k1 = k & 0xFFFF, k2 = (k >> 16) & 0xFFFF;
    cx_u8 c1 = needle[k1], c2 = needle[k2];
    cx_usize last = len - n;  // the last place the needle can start
    cx_usize p = 0;
#if defined(FIND_STEP)
    /* Each step's loads end at p + k + FIND_STEP - 1, which is inside the text while the starts it
     * tests, up to p + FIND_STEP - 1, are no later than `last`. */
    while (p <= last && last - p >= FIND_STEP - 1) {
        find_v a = *(const find_v*)(hay + p + k1);
        find_v b = *(const find_v*)(hay + p + k2);
        find_m m = FIND_MASK((a == (char)c1) & (b == (char)c2));
        while (m) {
            cx_usize j = p + FIND_AT(m);
            if (bytes_same(hay + j, needle, n)) return j;
            m &= m - 1;
        }
        p += FIND_STEP;
    }
    for (; p <= last; p++) {
        if (hay[p + k1] == c1 && hay[p + k2] == c2 && bytes_same(hay + p, needle, n)) return p;
    }
    return CX_NOT_FOUND;
#else
    const cx_u8* q = hay + k1;
    const cx_u8* stop = hay + last + k1 + 1;  // past the last place the rarest byte can be
    while (q < stop) {
        q = (const cx_u8*)memchr(q, c1, (size_t)(stop - q));
        if (!q) return CX_NOT_FOUND;
        const cx_u8* s = q - k1;
        if (s[k2] == c2 && bytes_same(s, needle, n)) return (cx_usize)(s - hay);
        q++;
    }
    return CX_NOT_FOUND;
#endif
}
cx_usize cx_str_find(cx_str hay, cx_str needle) { return cx_bytes_find(hay.ptr, hay.len, needle.ptr, needle.len); }

/* For std.regex: the first byte from `from` that a match can start with, or `len` if there's none.
 * `set` has a nonzero entry for each of them, `count` of them, and with three or fewer, `bytes`
 * holds them, one a byte. One is found by `memchr`; two or three by testing many bytes at once
 * for any of them, 32 or 16 with SIMD and 8 without, then looking at those one by one only when
 * one is there; more by the table, a byte at a time. */
#define RX_ONES 0x0101010101010101ull
#define RX_HIGHS 0x8080808080808080ull
#define RX_HAS_ZERO(v) (((v) - RX_ONES) & ~(v) & RX_HIGHS)
cx_usize cx_rx_skip(const cx_u8* hay, cx_usize len, cx_usize from, const cx_u8* set, cx_u32 count, cx_u32 bytes) {
    const cx_u8* p = hay + from;
    const cx_u8* end = hay + len;
    if (count == 1) {
        const cx_u8* q = (const cx_u8*)memchr(p, (int)(bytes & 0xFF), (size_t)(end - p));
        return q ? (cx_usize)(q - hay) : len;
    }
    if (count == 2 || count == 3) {
#if defined(FIND_STEP)
        char ca = (char)(bytes & 0xFF);
        char cb = (char)((bytes >> 8) & 0xFF);
        char cc = (char)(count == 3 ? (bytes >> 16) & 0xFF : (bytes >> 8) & 0xFF);
        while (end - p >= FIND_STEP) {
            find_v w = *(const find_v*)p;
            if (FIND_MASK((w == ca) | (w == cb) | (w == cc))) break;
            p += FIND_STEP;
        }
#endif
        cx_u64 a = RX_ONES * (bytes & 0xFF);
        cx_u64 b = RX_ONES * ((bytes >> 8) & 0xFF);
        cx_u64 c = count == 3 ? RX_ONES * ((bytes >> 16) & 0xFF) : b;
        while (end - p >= 8) {
            cx_u64 w;
            memcpy(&w, p, 8);
            if (RX_HAS_ZERO(w ^ a) | RX_HAS_ZERO(w ^ b) | RX_HAS_ZERO(w ^ c)) break;
            p += 8;
        }
    }
    while (p < end && !set[*p]) p++;
    return (cx_usize)(p - hay);
}

/* For std.regex: the first place from `from` where one of `count` strings, 1 to 8, of `k` bytes, 2 to 8,
 * back to back in `grams`, starts, or `len` if there's none (CLX-297). Every match of a pattern
 * such as `agggtaaa|tttaccct` or `[cgt]gggtaaa|tttaccc[acg]` starts with one of a few of them,
 * where its first bytes alone start nearly every place in DNA. With SIMD each step tests 32 or 16
 * places for their first `f` bytes, up to 4, all at once: the text is loaded at each of those
 * offsets once, and each string's bytes compared with the loads. Only where one passes is the
 * whole of each compared, so the search goes back to the regex only where one is: in DNA, 4 bytes
 * of one of four strings pass at one place in 64. */
/* Whether one of the strings is at `at`, where `k` bytes are there to read: the bytes as one
 * little-endian number, compared with each string's, a load and a compare each. */
static inline int rx_gram_at(const cx_u8* at, const cx_u8* end, const cx_u64* nums, cx_u32 count, cx_u32 k, cx_u64 mask) {
    cx_u64 x = 0;
    if (end - at >= 8) memcpy(&x, at, 8);
    else
        for (cx_u32 j = 0; j < k; j++) x |= (cx_u64)at[j] << (8 * j);
    x &= mask;
    int hit = 0;
    for (cx_u32 s = 0; s < count; s++) hit |= x == nums[s];
    return hit;
}

static inline __attribute__((always_inline)) cx_usize rx_grams_f(const cx_u8* hay, cx_usize len, cx_usize from, const cx_u8* grams, cx_u32 count, cx_u32 k, const cx_u32 f) {
    cx_usize last = len - k;  // the last place one can start
    cx_usize p = from;
    const cx_u8* end = hay + len;
    cx_u64 nums[8];
    cx_u64 mask = k >= 8 ? ~(cx_u64)0 : ((cx_u64)1 << (8 * k)) - 1;
    if (count > 8) count = 8;
    for (cx_u32 s = 0; s < count; s++) {
        nums[s] = 0;
        for (cx_u32 j = 0; j < k; j++) nums[s] |= (cx_u64)grams[(cx_usize)s * k + j] << (8 * j);
    }
#if defined(FIND_STEP)
    /* The strings' first `f` bytes, each different start once, a byte in every lane, made before
     * the loop rather than at each step. */
    find_v want[8][4];
    cx_u32 starts = 0;
    for (cx_u32 s = 0; s < count && s < 8; s++) {
        const cx_u8* g = grams + (cx_usize)s * k;
        int seen = 0;
        for (cx_u32 t = 0; t < s; t++) seen |= memcmp(grams + (cx_usize)t * k, g, f) == 0;
        if (seen) continue;
        for (cx_u32 j = 0; j < f; j++) memset(&want[starts][j], g[j], sizeof want[starts][j]);
        starts++;
    }
    /* Each step's loads end at p + f - 1 + FIND_STEP - 1, and the whole strings it compares at
     * p + FIND_STEP - 1 + k - 1 at most, inside the text while the places it tests, up to
     * p + FIND_STEP - 1, are no later than `last`. */
    while (p <= last && last - p >= FIND_STEP - 1) {
        find_v w[4];
        for (cx_u32 j = 0; j < f; j++) w[j] = *(const find_v*)(hay + p + j);
        find_v any = {0};  // all clear
        for (cx_u32 s = 0; s < starts; s++) {
            find_v m = w[0] == want[s][0];
            for (cx_u32 j = 1; j < f; j++) m &= w[j] == want[s][j];
            any |= m;
        }
        find_m hit = FIND_MASK(any);
        while (hit) {
            cx_usize at = p + FIND_AT(hit);
            if (k == f || rx_gram_at(hay + at, end, nums, count, k, mask)) return at;
            hit &= hit - 1;
        }
        p += FIND_STEP;
    }
#endif
    for (; p <= last; p++) {
        if (rx_gram_at(hay + p, end, nums, count, k, mask)) return p;
    }
    return len;
}

cx_usize cx_rx_find_grams(const cx_u8* hay, cx_usize len, cx_usize from, const cx_u8* grams, cx_u32 count, cx_u32 k) {
    if (len < k || from > len - k) return len;
    switch (k) {
    case 2: return rx_grams_f(hay, len, from, grams, count, 2, 2);
    case 3: return rx_grams_f(hay, len, from, grams, count, 3, 3);
    default: return rx_grams_f(hay, len, from, grams, count, k, 4);
    }
}

/* For std.regex: the first place from `from` where a match of a pattern such as `(?i)get|post` or
 * ` [45][0-9]{2} ` can start, by its first `k` bytes, 2 to 4, or `len` if there's none. The ways a
 * match can start are in 8 groups or fewer, a bit each, and each group has a set of bytes for each
 * of the `k` places. `tables` has 32 bytes for a place: for each low half of a byte the groups with
 * a byte like that there, then for each high half. A byte can be in a group's set only where both
 * have the group's bit, so a place that passes at every byte is one a match may start at, and the
 * regex looks there. A shuffle looks up 32 or 16 bytes at once, as in Hyperscan's Teddy. */
static inline int rx_sets_at(const cx_u8* at, const cx_u8* tables, cx_u32 k) {
    cx_u8 m = 0xFF;
    for (cx_u32 j = 0; j < k; j++) m &= tables[32 * j + (at[j] & 15)] & tables[32 * j + 16 + (at[j] >> 4)];
    return m != 0;
}
#if defined(__AVX2__)
#define RX_LOOKUP(t, i) ((rx_sets_v)__builtin_ia32_pshufb256((rx_sets_c)(t), (rx_sets_c)(i)))
#elif defined(__SSSE3__)
#define RX_LOOKUP(t, i) ((rx_sets_v)__builtin_ia32_pshufb128((rx_sets_c)(t), (rx_sets_c)(i)))
#elif defined(__aarch64__) || defined(_M_ARM64)
#define RX_LOOKUP(t, i) ((rx_sets_v)vqtbl1q_u8((uint8x16_t)(t), (uint8x16_t)(i)))
#endif
#if defined(RX_LOOKUP)
typedef cx_u8 rx_sets_v __attribute__((vector_size(FIND_STEP), aligned(1)));
typedef char rx_sets_c __attribute__((vector_size(FIND_STEP))); /* what the builtins take */
#endif
static inline __attribute__((always_inline)) cx_usize rx_sets_k(const cx_u8* hay, cx_usize len, cx_usize from, const cx_u8* tables, const cx_u32 k) {
    cx_usize last = len - k;  // the last place one can start
    cx_usize p = from;
#if defined(RX_LOOKUP)
    rx_sets_v lo[4], hi[4];
    for (cx_u32 j = 0; j < k; j++) {
        for (cx_u32 at = 0; at < FIND_STEP; at += 16) {
            memcpy((cx_u8*)&lo[j] + at, tables + 32 * j, 16);
            memcpy((cx_u8*)&hi[j] + at, tables + 32 * j + 16, 16);
        }
    }
    /* Each step's loads end at p + k - 1 + FIND_STEP - 1, inside the text while the places it tests,
     * up to p + FIND_STEP - 1, are no later than `last`. */
    while (p <= last && last - p >= FIND_STEP - 1) {
        rx_sets_v w = *(const rx_sets_v*)(hay + p);
        rx_sets_v m = RX_LOOKUP(lo[0], w & 15) & RX_LOOKUP(hi[0], w >> 4);
        for (cx_u32 j = 1; j < k; j++) {
            w = *(const rx_sets_v*)(hay + p + j);
            m &= RX_LOOKUP(lo[j], w & 15) & RX_LOOKUP(hi[j], w >> 4);
        }
        find_m hit = FIND_MASK((find_v)(m != 0));
        if (hit) return p + FIND_AT(hit);
        p += FIND_STEP;
    }
#endif
    for (; p <= last; p++) {
        if (rx_sets_at(hay + p, tables, k)) return p;
    }
    return len;
}

cx_usize cx_rx_find_sets(const cx_u8* hay, cx_usize len, cx_usize from, const cx_u8* tables, cx_u32 k) {
    if (len < k || from > len - k) return len;
    switch (k) {
    case 2: return rx_sets_k(hay, len, from, tables, 2);
    case 3: return rx_sets_k(hay, len, from, tables, 3);
    default: return rx_sets_k(hay, len, from, tables, 4);
    }
}

/* Whether `cx_rx_find_sets` has a shuffle to test many places at once with, which plain x86-64
 * doesn't: a byte at a time it's no faster than the regex. */
cx_u32 cx_rx_sets_fast(void) {
#if defined(RX_LOOKUP)
    return 1;
#else
    return 0;
#endif
}

/* For std.csv: the first byte from `from` that's `a`, `b` or `c`, or `len`, which ends a field
 * without quotes at the delimiter or a line break (CLX-188). A field is short, so the first step
 * mostly decides it: 16 or 32 bytes compared at once, the place taken from the mask, with no byte
 * loop after it. Only the last few bytes of the text go a byte at a time. */
cx_usize cx_bytes_find3(const cx_u8* hay, cx_usize len, cx_usize from, cx_u8 a, cx_u8 b, cx_u8 c) {
    const cx_u8* p = hay + from;
    const cx_u8* end = hay + len;
#if defined(FIND_STEP)
    while (end - p >= FIND_STEP) {
        find_v w = *(const find_v*)p;
        find_m m = FIND_MASK((w == (char)a) | (w == (char)b) | (w == (char)c));
        if (m) return (cx_usize)(p - hay) + FIND_AT(m);
        p += FIND_STEP;
    }
#endif
    while (p < end && *p != a && *p != b && *p != c) p++;
    return (cx_usize)(p - hay);
}

/* For std.html's `escape`: the same for five bytes, `&`, `<`, `>`, `"` and `'` (CLX-188). */
cx_usize cx_bytes_find5(const cx_u8* hay, cx_usize len, cx_usize from, cx_u8 a, cx_u8 b, cx_u8 c, cx_u8 d, cx_u8 e) {
    const cx_u8* p = hay + from;
    const cx_u8* end = hay + len;
#if defined(FIND_STEP)
    while (end - p >= FIND_STEP) {
        find_v w = *(const find_v*)p;
        find_m m = FIND_MASK((w == (char)a) | (w == (char)b) | (w == (char)c) | (w == (char)d) | (w == (char)e));
        if (m) return (cx_usize)(p - hay) + FIND_AT(m);
        p += FIND_STEP;
    }
#endif
    while (p < end && *p != a && *p != b && *p != c && *p != d && *p != e) p++;
    return (cx_usize)(p - hay);
}

/* For std.textwrap: the first byte from `from` that could start a line break as Python's
 * `splitlines` breaks lines, or `len`: a control below 0x1F, or 0xC2 or 0xE2, which lead U+0085 and
 * U+2028 and U+2029. Each is ASCII or a lead byte, so it's always where a rune starts. */
cx_usize cx_bytes_find_break(const cx_u8* hay, cx_usize len, cx_usize from) {
    const cx_u8* p = hay + from;
    const cx_u8* end = hay + len;
#if defined(FIND_STEP)
    while (end - p >= FIND_STEP) {
        find_v w = *(const find_v*)p;
        find_m m = FIND_MASK(((w > (char)-1) & (w < (char)0x1F)) | (w == (char)0xC2) | (w == (char)0xE2));
        if (m) return (cx_usize)(p - hay) + FIND_AT(m);
        p += FIND_STEP;
    }
#endif
    while (p < end && *p >= 0x1F && *p != 0xC2 && *p != 0xE2) p++;
    return (cx_usize)(p - hay);
}

/* For std.unicode's quick check: the first byte from `from`, a rune's start, that leads a rune
 * other than these, or `len`: a byte below `low`, and with `kinds` 1, 2 and 4 the three-byte runes
 * of CJK's ideographs, U+4E00 to U+9FFF; Hangul's syllables, U+AC00 to U+D7FF; and Latin Extended
 * Additional, U+1E00 to U+1EFF, which Vietnamese is written in. std.unicode passes the ones its
 * tables say are starters certainly in the form. Continuation bytes are passed over one by one,
 * after their lead, so what's returned is always a lead byte, where a rune starts. Each step
 * tests a lead with the byte after it, so it reads one byte past the step. */
cx_usize cx_bytes_skip_starters(const cx_u8* hay, cx_usize len, cx_usize from, cx_u8 low, cx_u8 kinds) {
    const cx_u8* p = hay + from;
    const cx_u8* end = hay + len;
#if defined(FIND_STEP)
    typedef cx_u8 skip_u __attribute__((vector_size(FIND_STEP), aligned(1)));
    find_m all = FIND_ALL;
    while (end - p >= FIND_STEP + 1) {
        skip_u w = *(const skip_u*)p;
        find_v ok = (find_v)(w < low);
        /* A step of only bytes below `low`, as ASCII text is, needs nothing more. */
        if ((FIND_MASK(ok) & all) != all) {
            skip_u x = *(const skip_u*)(p + 1);
            ok |= (find_v)((w & 0xC0) == 0x80);
            if (kinds & 1) ok |= (find_v)(((w >= 0xE5) & (w <= 0xE9)) | ((w == 0xE4) & (x >= 0xB8)));
            if (kinds & 2) ok |= (find_v)(((w >= 0xEB) & (w <= 0xED)) | ((w == 0xEA) & (x >= 0xB0)));
            if (kinds & 4) ok |= (find_v)((w == 0xE1) & (x >= 0xB8) & (x <= 0xBB));
            find_m m = ~FIND_MASK(ok) & all;
            if (m) return (cx_usize)(p - hay) + FIND_AT(m);
        }
        p += FIND_STEP;
    }
#endif
    while (p < end) {
        cx_u8 b = *p;
        cx_u8 x = end - p > 1 ? p[1] : 0;
        if (!(b < low || (b & 0xC0) == 0x80 ||
              ((kinds & 1) && ((b >= 0xE5 && b <= 0xE9) || (b == 0xE4 && x >= 0xB8))) ||
              ((kinds & 2) && ((b >= 0xEB && b <= 0xED) || (b == 0xEA && x >= 0xB0))) ||
              ((kinds & 4) && b == 0xE1 && x >= 0xB8 && x <= 0xBB)))
            break;
        p++;
    }
    return (cx_usize)(p - hay);
}
#undef RX_ONES
#undef RX_HIGHS
#undef RX_HAS_ZERO
#undef FIND_STEP
#undef FIND_MASK
#undef FIND_AT
#undef FIND_ALL

cx_usize cx_str_find_last(cx_str hay, cx_str needle) {
    if (needle.len > hay.len) return CX_NOT_FOUND;
    if (needle.len == 0) return hay.len;
    cx_u8 first = needle.ptr[0];
    for (cx_usize i = hay.len - needle.len + 1; i-- > 0;) {
        if (hay.ptr[i] == first && memcmp(hay.ptr + i + 1, needle.ptr + 1, needle.len - 1) == 0) return i;
    }
    return CX_NOT_FOUND;
}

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

#define CTX_FRAMES 16 /* kept on a thread; deeper ones are only counted */
#define CTX_TEXT 64
#define CTX_VALUES 4
#define CTX_LIST 32 /* kept for a panic, the loop owners' frames too */

typedef cx_ctx_frame ctx_frame;
_Static_assert(sizeof(((ctx_frame*)0)->text) == CTX_TEXT && sizeof(((ctx_frame*)0)->value) == CTX_VALUES * sizeof(cx_i64),
               "cx_ctx_frame holds CTX_TEXT bytes and CTX_VALUES numbers");

typedef struct ctx_stack {
    cx_u32 depth;
    cx_u32 outer_depth;            /* the frames `outer` had as the loop started */
    const struct ctx_stack* outer; /* in a chunk of a loop another thread owns: that thread's */
    ctx_frame f[CTX_FRAMES];
} ctx_stack;

static _Thread_local ctx_stack my_ctx;
static const void* ctx_of_thread(void) { return &my_ctx; }

/* Frames as a panic keeps them, the innermost first, and how many more there were. */
typedef cx_ctx_list ctx_list;
_Static_assert(sizeof(((ctx_list*)0)->f) == CTX_LIST * sizeof(ctx_frame), "cx_ctx_list holds CTX_LIST frames");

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

static void ctx_collect(ctx_list* out) { ctx_collect_from(&my_ctx, CTX_OWNERS, out); }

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
static void ctx_lines(void (*text)(const char*), const ctx_list* l) {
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

static void name_default(const char* prefix, cx_u64 n) {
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

#define CAP_AT 256
#define CAP_MESSAGE 4096
#define CAP_TRACE 16384
#define TRACE_SEG_MAX 128

typedef struct {
    void** frames;
    cx_u32 count;
    int mode;
    int ending;
} trace_seg;

struct panic_capture {
    int part; /* what's being written: 0 the message, 1 what isn't kept, such as the line end, 2 the trace */
    int quiet; /* only kept, not written: a static library's, or one `isolate` catches */
    size_t message_len, trace_len;
    char at[CAP_AT];
    char message[CAP_MESSAGE];
    char trace[CAP_TRACE];
    char thread[NAME_CAP];
    ctx_list context;
    trace_seg* segs;
    cx_u32 seg_count, seg_cap;
};

static void cap_text(char* to, size_t cap, size_t* len, const void* p, size_t n) {
    if (*len + n >= cap) n = cap - 1 - *len;
    if (n) memcpy(to + *len, p, n);
    *len += n;
    to[*len] = 0;
}

static void cap_clear_segs(panic_capture* c) {
    if (!c || !c->segs) return;
    for (cx_u32 i = 0; i < c->seg_count; i++) free(c->segs[i].frames);
    free(c->segs);
    c->segs = 0;
    c->seg_count = c->seg_cap = 0;
}

static void cap_free(panic_capture* c) {
    if (!c) return;
    cap_clear_segs(c);
    free(c);
}

#define TRACE_SEG_LIMIT 64

static void cap_add_frames(panic_capture* c, void* const* frames, cx_u32 count, int mode, int ending) {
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

static void cap_capture_trace(panic_capture* c, int mode, int ending) {
    void* frames[TRACE_SEG_MAX];
    int n = cx_trace_capture(frames, TRACE_SEG_MAX);
    if (n > 0) cap_add_frames(c, frames, (cx_u32)n, mode, ending);
}

static _Thread_local struct {
    char* buf;
    size_t cap;
    size_t* len;
} sym_out;

static void sym_emit(const char* s) {
    if (sym_out.buf) cap_text(sym_out.buf, sym_out.cap, sym_out.len, s, strlen(s));
}

static void cap_symbolize(panic_capture* c) {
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
static void cap_start(panic_capture* c, const char* at) {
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
static CX_COLD void lib_give_up(const char* at, const char* why);
#endif

/* A new one, or null if there's no memory for it, which in a static library ends the process. */
static panic_capture* cap_new(const char* at) {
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
static panic_capture hook_rec; /* the panic the hook is given */
static cx_u32 hook_deadline_ms;
static int hook_ready;     /* set once `hook_rec` is whole */
static int hook_text_lock; /* held while a panic's text is written, so two don't mix */
/* How the panic this thread is writing goes, with a hook: 1 as without one, since the program is
 * already ending; 2 the one the hook is given; 3 one after it; 4 one that ends the program at once,
 * in the hook, or in another panic's text. */
static _Thread_local int panic_how;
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
static int hook_claim(void) {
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
static CX_COLD void hook_panic_end(void) {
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
    /* SIGSEGV and SIGBUS go to the stack overflow's handler, which passes on what isn't one. */
    struct sigaction a;
    memset(&a, 0, sizeof a);
    a.sa_sigaction = hook_signal;
    a.sa_flags = SA_SIGINFO | SA_ONSTACK;
    sigemptyset(&a.sa_mask);
    sigaction(SIGILL, &a, NULL);
    sigaction(SIGFPE, &a, NULL);
    sigaction(SIGABRT, &a, NULL);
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
static const ctx_list* catch_context(void);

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

static CX_COLD void par_panicked(void);

static void lib_panic_begin(const char* at);
static CX_COLD void lib_finish(void);
static void lib_trace_begin(void);
static int catch_takes(void);
static int catch_here(void);
static CX_COLD void catch_fatal_end(void);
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
static void poll_later(void) { cx_plugin_poll_at = cx_fuel > CX_POLL_TICKS ? cx_fuel - CX_POLL_TICKS : 0; }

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
static cx_usize stack_end(void) {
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

/* --- parallel for ---------------------------------------------------------------------------
 * `parallel for` runs its body on a pool of threads that the calling thread takes part in. The
 * iterations are split into chunks. Each thread of a loop has a range of them, which it runs in
 * order, and a thread whose range is used up takes half of what's left of another's: all of it,
 * if that thread hasn't come yet (CLX-257). So a thread claims its chunks from a cache line of
 * its own, and a loop of cheap iterations doesn't have every thread wait on one counter, while
 * one of slow or uneven iterations still evens out. The checker makes sure no two iterations
 * touch the same memory (D21), so what they compute can't depend on which thread ran what.
 * What they print is kept per chunk and written in chunk order when the loop ends, and a panic
 * reports the first iteration that panicked, after the output of every iteration before it. So
 * the output is the same with one thread and with many, too.
 *
 * The outermost loop is the top job. Its owner posts the job's word to the tickets of the
 * workers with chunks to claim. Workers spin for a new ticket before sleeping on it. A worker
 * joins the top job by writing the job's word into its own completion line and then checking
 * that the job's word hasn't changed, and
 * once it has no chunks left to run it adds how many it ran (CLX-258). The job's owner adds those
 * up until every chunk has run, closes the job, and waits for each worker's line to let go of it,
 * so no thread reads a job after that, a sleeping thread is never waited for, and no two threads
 * write the same cache line to join and leave. An inner job counts its helpers in its `active`
 * instead, since few threads come to one.
 *
 * A loop whose iterations each took less than `PAR_ALONE_NS` the last time it ran starts on the
 * thread that reaches it, in batches that double, and hands the rest to the pool once what's
 * left looks like more than `PAR_ALONE_US` of work at the rate so far. So a small loop costs
 * about what a `for` does, and a big one starts on the pool an iteration or so late. Each
 * loop's body is a function of its own, so a table keyed by it holds each loop's time an
 * iteration, measured on the thread that runs the loop. A loop inside one that runs alone,
 * outside a chunk, runs on the same pool, which nothing else is using then.
 *
 * The top job's chunks start out split evenly between its threads. An inner job's start out
 * with its owner, and the threads that help take theirs from there. After a panic, the chunks
 * before the first one that panicked still run, and the rest are skipped.
 *
 * A loop inside a chunk is an inner job, in one of `PAR_NESTED` slots. A thread with no chunks
 * of the top job left to claim stays in it and helps inner jobs, until every chunk of the top
 * job has finished, so a region that runs a loop of its own gets the threads the other regions
 * aren't using. An inner job's output goes into the chunk that opened it, in chunk order, and a
 * panic in it is a panic in that chunk, once the chunks before the one that panicked are done.
 * With every slot taken, a loop runs on the thread that reaches it. */

#define PAR_NONE (~(cx_u64)0)
/* How long a worker spins before it sleeps, waiting for the next loop while loops have been coming
 * close together, or for an inner job to help with while the loop's chunks open them. Otherwise
 * it spins only `PAR_SPIN_BRIEF_NS`, which catches a loop that follows at once: a worker spinning
 * the whole time after each loop of a program that runs a few loops a frame or a tick burned
 * about a processor for every five workers, and under a container's CPU quota that time was
 * taken from the threads doing the work (CLX-658). */
#define PAR_SPIN_NS 200000u
#define PAR_SPIN_BRIEF_NS 20000u
#define PAR_CHUNKS 64       /* chunks per thread, so the last chunk to finish holds the rest up little */
#define PAR_CHUNK_US 20     /* at least, for a loop whose time an iteration is known, so claiming a chunk costs little */
#define PAR_NESTED 64       /* inner jobs open at once, one bit each of a pool's `open` */
#define PAR_SHARED __attribute__((aligned(128))) /* its own pair of cache lines */
#define PAR_ALONE_US 3      /* a loop that looks like less work than this runs on one thread */
#define PAR_ALONE_NS 500    /* a loop whose iterations take less than this starts on one thread */
#define PAR_SITES 1024      /* loops whose time an iteration is kept */

typedef void (*par_body)(void* ctx, cx_u64 begin, cx_u64 end);

/* A thread's range of a loop's chunks, `lo` to `hi`, as `lo << 32 | hi`, with `PAR_JOINED` set
 * once its thread has come. Its thread takes chunks from `lo`, and others take them from `hi`. */
typedef struct {
    PAR_SHARED cx_u64 word;
} par_range;

#define PAR_JOINED ((cx_u64)1 << 63)
#define PAR_LO(w) ((cx_u32)((w) >> 32) & 0x7fffffffu)
#define PAR_HI(w) ((cx_u32)(w))
#define PAR_RANGE(lo, hi) ((cx_u64)(lo) << 32 | (cx_u64)(hi))

/* A chunk's output: segments of one byte naming the stream (1 for standard error), the length,
 * and the bytes. */
typedef struct {
    unsigned char* p;
    size_t len, cap;
    size_t last; /* where the last segment starts, or SIZE_MAX */
} par_out;

struct par_pool;

/* A loop's chunks. Its owner writes the first part before opening it, and nothing changes that
 * while it's open. */
typedef struct par_job {
    par_body body;
    void* ctx;
    cx_u64 base, n, chunk, chunks; /* iterations `base` to `base + n` */
    unsigned char* done; /* per chunk: whether it has run, for a panic */
    par_out** outs;      /* per chunk: what it printed, once it prints */
    cx_u64 cap;          /* the length of both */
    par_range* ranges;   /* per thread of the loop, by `par_slot` */
    cx_u32 slots;        /* its threads */
    cx_u32 ranges_cap;   /* the length of `ranges` */
    struct par_pool* pool; /* the pool it runs on */
    /* An inner job: the chunk its owner was running when it opened it, where its output goes. */
    struct par_job* up;
    cx_u64 up_chunk;
    int up_owner;
    unsigned slot;
    PAR_SHARED cx_u32 word;   /* jobs opened * 2, plus 1 while one is open */
    PAR_SHARED cx_u32 active; /* an inner job: threads in it besides its owner */
    PAR_SHARED cx_u64 panic;  /* the first chunk that panicked */
    /* Whether its panics are caught: always in a static library, and in a program when the loop
     * is inside `isolate`, or inside a chunk of a job whose are (CLX-535). */
    int caught;
    /* What the first chunk that panicked said, for the owner to give a static library's host
     * (CLX-407), `isolate`, or a program's hook: a `panic_capture`, the chunk it's from, and a
     * lock for the two. */
    panic_capture* cap_rec;
    cx_u64 cap_chunk;
    int cap_lock;
    /* Its owner's context as it opened it, which its chunks on other threads work under. */
    const ctx_stack* ctx_owner;
    cx_u32 ctx_depth;
} par_job;

/* A worker's completion line and its notification address. Only the worker writes `in`:
 * the top job's `word << 32`, plus 1 and the chunks run once it has none left, or 0 outside it. */
typedef struct {
    PAR_SHARED cx_u64 in;
    PAR_SHARED cx_u32 ticket; /* odd: top job's word; even: preceding job, inner work only */
    cx_u32 parked;
    cx_u32* active;
    cx_u32 bit;
    PAR_SHARED cx_u32 group_active;
#ifdef __linux__
    cx_u32* epoch; /* the first worker's epoch in this group of 32 */
    PAR_SHARED cx_u32 group_epoch;
#endif
} par_line;

/* A pool of threads: the main thread's, which a `parallel for` runs on unless it names another,
 * or one a program made with std.pool's `Pool.new`, which `parallel(pool) for` runs on (CLX-71).
 * The thread that runs a loop on it owns its top job, and its workers help with that and with
 * the inner jobs the top job's chunks open. One thread at a time runs a loop on a pool of the
 * program's; another waits for it. */
typedef struct par_pool {
    par_job top;
    par_job nest[PAR_NESTED];
    PAR_SHARED cx_u64 taken;         /* bit k: a thread owns `nest[k]` */
    PAR_SHARED cx_u64 open;          /* bit k: `nest[k]` is open */
    PAR_SHARED cx_u32 help_word;     /* changes when an inner job opens or the top job's chunks finish */
    PAR_SHARED cx_u32 help_sleepers; /* threads asleep on it */
    PAR_SHARED cx_u32 busy;          /* a program's pool: a thread runs a loop on it */
    PAR_SHARED cx_u32 busy_sleepers; /* threads asleep waiting for it */
    PAR_SHARED cx_u32 alive;         /* a program's pool: workers that haven't stopped */
    cx_u32 stop;                     /* a program's pool: its workers stop */
    /* How long workers spin waiting for the next loop, and whether the running top job's site
     * opened inner jobs the last time it ran; only the owner writes them, and only when they
     * change, so back-to-back loops never bounce this cache line (CLX-658). */
    PAR_SHARED cx_u32 spin;
    cx_u32 nested;
    cx_u32 invited; /* the current job has invited its spare workers to help inner jobs */
    PAR_SHARED cx_u64 offer; /* sparse top job's word and remaining worker slots */
    cx_u32 offer_width;
    PAR_SHARED cx_u32 opened; /* inner jobs opened, ever */
    cx_usize target;          /* threads to use, its owner included; 0 in the main pool until set or read */
    /* Owner-only fields on their own cache line, away from worker reads. */
    PAR_SHARED cx_u64 closed_at; /* when the last top job closed, by `cx_clock_ns`, or 0 */
    par_line** lines;            /* each worker's, by its number, which only the owner reads */
    cx_usize lines_cap;
    cx_usize started;            /* worker threads started */
} par_pool;

static par_pool par_main = {.top = {.panic = PAR_NONE}};

static _Thread_local par_job* par_cur; /* the job whose chunk this thread is running */
static _Thread_local cx_u64 par_chunk; /* that chunk */
static _Thread_local int par_owner;    /* this thread owns `par_cur` */
static _Thread_local int par_worker;   /* this is a worker thread */
static _Thread_local int par_ending;   /* the inner jobs this thread is ending a panic in */
/* This thread's range in its pool's jobs: 0 for the top job's owner, a worker's number + 1. */
static _Thread_local cx_u32 par_slot;
static _Thread_local cx_u32 par_top_slot; /* a worker's admitted range in the top job */
static _Thread_local cx_u32 par_victim; /* the range it last took chunks from */
static _Thread_local par_line* par_mine; /* a worker's own line */
/* The pool of the loop this thread runs alone, outside a chunk. */
static _Thread_local struct par_pool* par_home;
/* The program's pool this thread has taken to run a loop on, which a panic in a static library
 * gives back (CLX-407). */
static _Thread_local struct par_pool* par_taken;

static void par_pause(void) { CX_SPIN_PAUSE(); }

/* A clock for timing loops, in what it counts: `par_tick_hz` a second. */
#ifdef _WIN32
static cx_u64 par_ticks(void) {
    LARGE_INTEGER now;
    QueryPerformanceCounter(&now);
    return (cx_u64)now.QuadPart;
}
#define par_tick_hz counter_hz
#else
static cx_u64 par_ticks(void) {
    struct timespec ts;
    clock_gettime(CLOCK_MONOTONIC, &ts);
    return (cx_u64)ts.tv_sec * 1000000000u + (cx_u64)ts.tv_nsec;
}
#define par_tick_hz 1000000000u
#endif

/* A loop's time an iteration, in ticks << 20, by its body: 0 if it hasn't run, and at least 1 once
 * it has; and the body, if it's this one, whose chunks opened inner jobs the last time it ran as a
 * top job. Threads read and write it without a lock, since a wrong guess only costs time. */
typedef struct {
    par_body body;
    cx_u64 cost;
    par_body nested;
} par_site;

static par_site par_sites[PAR_SITES];

static par_site* par_site_of(par_body body) {
    cx_u64 h = (cx_u64)(uintptr_t)body * 0x9E3779B97F4A7C15u;
    return &par_sites[h >> 54];
}

static cx_u64 par_cost(par_site* site, par_body body) {
    if (__atomic_load_n(&site->body, __ATOMIC_RELAXED) != body) return 0;
    return __atomic_load_n(&site->cost, __ATOMIC_RELAXED);
}

/* Keeps `iters` iterations in `ticks` as the loop's time an iteration, unless it's within a factor
 * of 2 of what's kept, so threads running the same loop don't all write it. */
static void par_learn(par_site* site, par_body body, cx_u64 ticks, cx_u64 iters) {
    if (!iters) return;
    cx_u64 cost = ticks >= ((cx_u64)1 << 43) ? ~(cx_u64)0 >> 1 : (ticks << 20) / iters;
    if (cost == 0) cost = 1;
    cx_u64 was = par_cost(site, body);
    if (was && cost <= was * 2 && cost * 2 >= was) return;
    __atomic_store_n(&site->body, body, __ATOMIC_RELAXED);
    __atomic_store_n(&site->cost, cost, __ATOMIC_RELAXED);
}

/* Whether a loop whose iterations take `cost` starts on one thread. */
static int par_cheap(cx_u64 cost) {
    return cost && cost < ((cx_u64)par_tick_hz * PAR_ALONE_NS / 1000000000u << 20);
}

#ifdef _WIN32
static void par_sleep(cx_u32* word, cx_u32 seen) { WaitOnAddress(word, &seen, sizeof seen, INFINITE); }
static void par_wake(cx_u32* word) { WakeByAddressAll(word); }
static void par_yield(void) { SwitchToThread(); }
#elif defined(CX_IOS)
static void par_sleep(cx_u32* word, cx_u32 seen) { os_sync_wait_on_address(word, seen, sizeof seen, OS_SYNC_WAIT_ON_ADDRESS_NONE); }
static void par_wake(cx_u32* word) { os_sync_wake_by_address_all(word, sizeof *word, OS_SYNC_WAKE_BY_ADDRESS_NONE); }
static void par_yield(void) { sched_yield(); }
#elif defined(__APPLE__)
static void par_sleep(cx_u32* word, cx_u32 seen) { __ulock_wait(CX_UL_COMPARE_AND_WAIT, word, seen, 0); }
static void par_wake(cx_u32* word) { __ulock_wake(CX_UL_COMPARE_AND_WAIT | CX_ULF_WAKE_ALL, word, 0); }
static void par_yield(void) { sched_yield(); }
#else
static void par_sleep(cx_u32* word, cx_u32 seen) { syscall(SYS_futex, word, FUTEX_WAIT_PRIVATE, seen, NULL, NULL, 0); }
static void par_wake(cx_u32* word) { syscall(SYS_futex, word, FUTEX_WAKE_PRIVATE, INT_MAX, NULL, NULL, 0); }
static void par_yield(void) { sched_yield(); }
#endif

/* Linux can wake a subset of a futex's waiters in one call. Tickets still say which jobs
 * a worker can join; the group epoch closes the race between checking a ticket and sleeping. */
static void par_notify(par_pool* p, cx_usize begin, cx_usize end, cx_u32 ticket, int stop, cx_usize parked_only) {
#ifdef __linux__
    cx_u32 mask = 0;
#endif
    for (cx_usize k = begin; k < end; k++) {
        par_line* line = p->lines[k];
        int parked = 0;
        if (!parked_only || (parked = __atomic_load_n(&line->parked, __ATOMIC_SEQ_CST))) {
            cx_u32 next = stop ? __atomic_load_n(&line->ticket, __ATOMIC_RELAXED) + 2 : ticket;
            __atomic_store_n(&line->ticket, next, __ATOMIC_SEQ_CST);
            if (!parked_only) parked = __atomic_load_n(&line->parked, __ATOMIC_SEQ_CST);
        }
        int last = parked_only && parked && --parked_only == 0;
#ifdef __linux__
        if (parked) mask |= line->bit;
        if (mask && (k % 32 == 31 || k + 1 == end || last)) {
            __atomic_fetch_add(line->epoch, 1, __ATOMIC_SEQ_CST);
            syscall(SYS_futex, line->epoch, FUTEX_WAKE_BITSET | FUTEX_PRIVATE_FLAG, INT_MAX, NULL, NULL, mask);
            mask = 0;
        }
#else
        if (parked) par_wake(&line->ticket);
#endif
        if (last) break;
    }
}

static void par_park(par_line* line, cx_u32 ticket) {
#ifdef __linux__
    cx_u32 epoch = __atomic_load_n(line->epoch, __ATOMIC_SEQ_CST);
    if (__atomic_load_n(&line->ticket, __ATOMIC_SEQ_CST) == ticket) {
        syscall(SYS_futex, line->epoch, FUTEX_WAIT_BITSET | FUTEX_PRIVATE_FLAG, epoch, NULL, NULL, line->bit);
    }
#else
    if (__atomic_load_n(&line->ticket, __ATOMIC_SEQ_CST) == ticket) par_sleep(&line->ticket, ticket);
#endif
}

static CX_COLD void par_fail(const char* what) {
    take_exit();
    fputs(what, stderr);
    fflush(stderr);
    end_now(101);
}

static void par_write(int stream, const void* p, size_t n) {
    par_out** slot = &par_cur->outs[par_chunk];
    par_out* o = *slot;
    if (!o) {
        o = calloc(1, sizeof *o);
        if (!o) par_fail("panic at <memory>: out of memory\n");
        o->last = SIZE_MAX;
        *slot = o;
    }
    size_t need = o->len + 1 + sizeof(size_t) + n;
    if (need > o->cap) {
        size_t cap = o->cap ? o->cap * 2 : 256;
        if (cap < need) cap = need;
        unsigned char* q = realloc(o->p, cap);
        if (!q) par_fail("panic at <memory>: out of memory\n");
        o->p = q;
        o->cap = cap;
    }
    size_t len;
    if (o->last != SIZE_MAX && o->p[o->last] == stream) {
        memcpy(&len, o->p + o->last + 1, sizeof len);
        len += n;
        memcpy(o->p + o->last + 1, &len, sizeof len);
    } else {
        o->last = o->len;
        o->p[o->len] = (unsigned char)stream;
        len = n;
        memcpy(o->p + o->len + 1, &len, sizeof len);
        o->len += 1 + sizeof len;
    }
    memcpy(o->p + o->len, p, n);
    o->len += n;
}

/* Writes what chunks [0, upto) of `j` printed, in order, as if they'd printed it themselves:
 * into the chunk running on this thread, or out. */
static void par_replay(par_job* j, cx_u64 upto) {
    for (cx_u64 c = 0; c < upto; c++) {
        par_out* o = j->outs[c];
        if (!o) continue;
        for (size_t at = 0; at < o->len;) {
            int stream = o->p[at];
            size_t len;
            memcpy(&len, o->p + at + 1, sizeof len);
            at += 1 + sizeof len;
            if (par_cur) {
                par_write(stream, o->p + at, len);
            } else if (stream) {
                flush_out();
                err_bytes(o->p + at, len);
            } else {
                out_bytes(o->p + at, len);
            }
            at += len;
        }
        free(o->p);
        free(o);
        j->outs[c] = 0;
    }
}

/* Room for `chunks` chunks in `j`, none run and none printed. Only its owner calls this. */
static void par_size(par_job* j, cx_u64 chunks) {
    if (chunks > j->cap) {
        free(j->done);
        free(j->outs);
        j->done = malloc(chunks);
        j->outs = calloc(chunks, sizeof *j->outs);
        if (!j->done || !j->outs) par_fail("panic at <memory>: out of memory\n");
        j->cap = chunks;
    }
    memset(j->done, 0, chunks);
}

/* Closes `j`, if it's open, so no thread joins it from now on. */
static void par_close(par_job* j) {
    cx_u32 w = __atomic_load_n(&j->word, __ATOMIC_RELAXED);
    if (w & 1) __atomic_store_n(&j->word, w + 1, __ATOMIC_SEQ_CST);
}

/* Wakes the threads helping `p`'s inner jobs: one has opened, or the top job's chunks have
 * finished. */
static void par_nudge(par_pool* p) {
    __atomic_fetch_add(&p->help_word, 1, __ATOMIC_SEQ_CST);
    if (__atomic_load_n(&p->help_sleepers, __ATOMIC_SEQ_CST)) par_wake(&p->help_word);
}

/* Moves part of another thread's range of `j` into `mine`, which is empty: half of what's left,
 * rounded up, or all of it if that thread hasn't come. Returns 0 if every other range is empty.
 * The ranges only hold chunk numbers, so they need no ordering of their own. */
static int par_steal(par_job* j, par_range* mine) {
    cx_u32 slots = j->slots;
    cx_u32 v = par_victim < slots ? par_victim : 0;
    for (cx_u32 k = 0; k < slots; k++, v = v + 1 == slots ? 0 : v + 1) {
        par_range* r = &j->ranges[v];
        if (r == mine) continue;
        cx_u64 w = __atomic_load_n(&r->word, __ATOMIC_RELAXED);
        for (;;) {
            cx_u32 lo = PAR_LO(w), hi = PAR_HI(w);
            if (lo >= hi) break;
            cx_u32 mid = w & PAR_JOINED ? hi - (hi - lo + 1) / 2 : lo;
            if (__atomic_compare_exchange_n(&r->word, &w, (w & PAR_JOINED) | PAR_RANGE(lo, mid), 1, __ATOMIC_RELAXED, __ATOMIC_RELAXED)) {
                __atomic_store_n(&mine->word, PAR_JOINED | PAR_RANGE(mid, hi), __ATOMIC_RELAXED);
                par_victim = v;
                return 1;
            }
        }
    }
    return 0;
}

/* What a loop's owner measures: the ticks it took over the chunks of its own range, and their
 * iterations, until it ran out of them. */
typedef struct {
    cx_u64 ticks, iters;
} par_meter;

/* Runs chunks of `j` from this thread's range, and from others' once that's used up, until none
 * are left, as its owner or as a helper. After a panic it skips the chunks from the first one
 * that panicked on. Its owner passes `m`. Never inlined, so a stack trace tells a chunk's body
 * from a loop that runs where it is. */
static __attribute__((noinline)) cx_u64 par_claim(par_job* j, int owner, par_meter* m) {
    par_job* was = par_cur;
    cx_u64 was_chunk = par_chunk;
    int was_owner = par_owner;
    par_cur = j;
    par_owner = owner;
    par_buffered = 1;
    /* A helper's chunks work under the context the loop's owner had as it opened the loop, and
     * each chunk starts with what it started with, as an iteration run alone would (std.panic). */
    const ctx_stack* was_outer = my_ctx.outer;
    cx_u32 was_outer_depth = my_ctx.outer_depth, was_depth = my_ctx.depth;
    if (!owner) {
        my_ctx.outer = j->ctx_owner;
        my_ctx.outer_depth = j->ctx_depth;
        my_ctx.depth = 0;
    }
    cx_u32 ctx_base = my_ctx.depth;
    par_range* mine = &j->ranges[j == &j->pool->top ? par_top_slot : par_slot];
    cx_u64 ran = 0, start = m ? par_ticks() : 0, iters = 0;
    for (;;) {
        cx_u64 w = __atomic_load_n(&mine->word, __ATOMIC_RELAXED);
        cx_u32 lo = PAR_LO(w);
        if (lo >= PAR_HI(w)) {
            if (m) {
                m->ticks = par_ticks() - start;
                m->iters = iters;
                m = 0;
            }
            if (par_steal(j, mine)) continue;
            break;
        }
        if (!__atomic_compare_exchange_n(&mine->word, &w, PAR_JOINED | (w + ((cx_u64)1 << 32)), 1, __ATOMIC_RELAXED, __ATOMIC_RELAXED)) continue;
        cx_u64 c = lo;
        if (c >= __atomic_load_n(&j->panic, __ATOMIC_RELAXED)) continue;
        par_chunk = c;
        my_ctx.depth = ctx_base;
        cx_u64 begin = c * j->chunk;
        cx_u64 end = j->n - begin < j->chunk ? j->n : begin + j->chunk;
        j->body(j->ctx, j->base + begin, j->base + end);
        __atomic_store_n(&j->done[c], 1, __ATOMIC_RELEASE);
        ran++;
        iters += end - begin;
    }
    par_cur = was;
    par_chunk = was_chunk;
    par_owner = was_owner;
    par_buffered = was != 0;
    my_ctx.outer = was_outer;
    my_ctx.outer_depth = was_outer_depth;
    my_ctx.depth = was_depth;
    return ran;
}

static int lib_run(int kind, const char* name, void (*run)(void*), void* args);
static void lib_help_turn(void* j);
static int catch_job(void);
/* What a catch point is for (see "catching panics" below): `isolate`'s call; a static library's
 * `@export_c` call or thread, which the host hears of; a `parallel for` worker's turn; a
 * thread's turn helping an inner loop; a plugin's call, in a heap of its own (CLX-74); or a
 * plugin library's `@export_c` call whose panic goes on to the program it's bound to, which
 * catches it (CLX-623). */
enum { CATCH_ISOLATE, CATCH_LIBRARY, CATCH_WORKER, CATCH_HELPER, CATCH_PLUGIN, CATCH_HOST };

/* Runs chunks of every open inner job of `p` once. Returns whether there were any. */
static int par_help_once(par_pool* p, cx_u32 top) {
    cx_u64 open = __atomic_load_n(&p->open, __ATOMIC_ACQUIRE);
    int helped = 0;
    while (open) {
        par_job* j = &p->nest[__builtin_ctzll(open)];
        open &= open - 1;
        cx_u32 w = __atomic_load_n(&j->word, __ATOMIC_SEQ_CST);
        if (!(w & 1)) continue;
        __atomic_fetch_add(&j->active, 1, __ATOMIC_SEQ_CST);
        if (__atomic_load_n(&j->word, __ATOMIC_SEQ_CST) == w &&
            __atomic_load_n(&p->top.word, __ATOMIC_SEQ_CST) == top && par_slot < j->slots) {
            /* A chunk that panics comes back here when the job's panics are caught (CLX-535). */
            if (j->caught) (void)lib_run(CATCH_HELPER, NULL, lib_help_turn, j);
            else par_claim(j, 0, 0);
            helped = 1;
        }
        __atomic_fetch_sub(&j->active, 1, __ATOMIC_RELEASE);
    }
    return helped;
}

/* On a worker with no chunks of `p`'s top job left to run, its word `w`: helps inner jobs until
 * the owner closes the job, once every chunk has run, sleeping when there's been nothing to help
 * for a while. In a loop whose chunks opened no inner jobs the last time it ran, it's only
 * waiting for the next loop, so it spins as long as a worker waiting for one, then sleeps till
 * the next loop opens, so the owner doesn't wake it as the job closes (CLX-658). */
static void par_help(par_pool* p, par_line* line, cx_u32 w, cx_u32 ticket, int inner_only) {
    int nested = inner_only || __atomic_load_n(&p->nested, __ATOMIC_RELAXED);
    cx_u64 limit = nested ? PAR_SPIN_NS : __atomic_load_n(&p->spin, __ATOMIC_RELAXED);
    cx_u64 start = cx_clock_ns();
    for (unsigned spins = 1;; spins++) {
        if (__atomic_load_n(&p->top.word, __ATOMIC_ACQUIRE) != w) return;
        if (__atomic_load_n(&p->top.panic, __ATOMIC_RELAXED) != PAR_NONE) return;
        cx_u32 seen = nested ? __atomic_load_n(&p->help_word, __ATOMIC_SEQ_CST) : 0;
        if (par_help_once(p, w)) {
            start = cx_clock_ns();
            continue;
        }
        par_pause();
        if (spins % 64 || cx_clock_ns() - start <= limit) continue;
        if (!nested) {
            __atomic_store_n(&line->parked, 1, __ATOMIC_SEQ_CST);
            if (__atomic_load_n(&p->invited, __ATOMIC_SEQ_CST)) {
                nested = 1;
                limit = PAR_SPIN_NS;
            } else if (__atomic_load_n(&p->top.word, __ATOMIC_SEQ_CST) == w && __atomic_load_n(&p->top.panic, __ATOMIC_SEQ_CST) == PAR_NONE) {
                par_park(line, ticket);
            }
            __atomic_store_n(&line->parked, 0, __ATOMIC_RELAXED);
            start = cx_clock_ns();
            continue;
        }
        __atomic_fetch_add(&p->help_sleepers, 1, __ATOMIC_SEQ_CST);
        if (__atomic_load_n(&p->help_word, __ATOMIC_SEQ_CST) == seen && __atomic_load_n(&p->top.word, __ATOMIC_SEQ_CST) == w) {
            par_sleep(&p->help_word, seen);
        }
        __atomic_fetch_sub(&p->help_sleepers, 1, __ATOMIC_RELAXED);
        start = cx_clock_ns();
    }
}

/* Waits until no thread but its owner is in `j`, which its owner has closed. */
static void par_drain(par_job* j) {
    for (unsigned spins = 0; __atomic_load_n(&j->active, __ATOMIC_SEQ_CST); spins++) {
        if (spins < 4096) par_pause();
        else par_yield();
    }
}

/* After a panic in `p`'s top job, on the thread that owns it: once every chunk before the first
 * one that panicked has run, writes their output and that chunk's, which ends with the panic
 * message and the frames inside the loop, then the frames outside it, and exits. The job stays
 * open until then, since a range of chunks before the one that panicked may belong to a worker
 * that hasn't come yet. */
static CX_COLD void lib_par_end(par_pool* p, cx_u32 w, cx_u64 first);
static CX_COLD void lib_jump(void);

/* A chunk of `j`, `c`, panicked on this thread: its text is kept in `j` if it's the first, for
 * the job's owner, and this thread has none. */
static void cap_par_keep(par_job* j, cx_u64 c) {
    panic_capture* mine = panic_cap;
    panic_cap = 0;
    while (__atomic_exchange_n(&j->cap_lock, 1, __ATOMIC_ACQUIRE)) CX_SPIN_PAUSE();
    if (c < j->cap_chunk) {
        cap_free(j->cap_rec);
        j->cap_rec = mine;
        j->cap_chunk = c;
        mine = 0;
    }
    __atomic_store_n(&j->cap_lock, 0, __ATOMIC_RELEASE);
    cap_free(mine);
}

/* On `j`'s owner, once it ends a panic in it: the first panicking chunk's text becomes this
 * thread's, for the frames outside the loop to be added to. */
static void cap_par_take(par_job* j) {
    while (__atomic_exchange_n(&j->cap_lock, 1, __ATOMIC_ACQUIRE)) CX_SPIN_PAUSE();
    panic_capture* c = j->cap_rec;
    j->cap_rec = 0;
    j->cap_chunk = PAR_NONE;
    __atomic_store_n(&j->cap_lock, 0, __ATOMIC_RELEASE);
#ifndef CX_STATICLIB
    if (panic_cap == &hook_rec) panic_cap = 0;
#endif
    cap_free(panic_cap);
    panic_cap = c ? c : cap_new("<parallel>");
    if (panic_cap) {
        panic_cap->part = 2;
        /* `isolate`'s, which isn't written. */
        if (j->caught) panic_cap->quiet = 1;
    }
}

static CX_COLD void par_end_panic(par_pool* p) {
    int caught = p->top.caught;
#ifndef CX_STATICLIB
    /* A loop inside `isolate` gives it the panic, not the hook. */
    int hooked = !caught && __atomic_load_n(&hook_armed, __ATOMIC_ACQUIRE);
    if (hooked) {
        panic_how = hook_claim();
        if (panic_how == 1) take_exit();
    } else if (!caught) {
        take_exit();
    }
#endif
    cx_u64 first;
    for (unsigned spins = 0;; spins++) {
        first = __atomic_load_n(&p->top.panic, __ATOMIC_ACQUIRE);
        cx_u64 c = 0;
        while (c < first && __atomic_load_n(&p->top.done[c], __ATOMIC_ACQUIRE)) c++;
        if (c == first) break;
        if (spins < 4096) par_pause();
        else par_yield();
    }
    cx_u32 open = __atomic_load_n(&p->top.word, __ATOMIC_ACQUIRE);
    par_close(&p->top);
    par_cur = 0;
    par_buffered = 0;
    to_stderr = 0;
    par_replay(&p->top, first + 1);
    flush_out();
    if (caught) lib_par_end(p, open, first);
#ifndef CX_STATICLIB
    if (hooked) cap_par_take(&p->top);
#endif
    fmt_to = 0;
    to_stderr = 1;
    cx_trace_write(panic_text, 2, 0);
    fflush(stderr);
#ifndef CX_STATICLIB
    if (panic_how > 1) {
        /* The loop's panic is the one the hook is given. */
        if (panic_how == 2) {
            if (panic_cap) {
                hook_rec = *panic_cap;
                hook_rec.segs = 0;
                hook_rec.seg_count = hook_rec.seg_cap = 0;
                /* The thread that ran the loop, which a chunk's would be if it ran alone. */
                size_t n = 0;
                hook_rec.thread[0] = 0;
                cap_text(hook_rec.thread, NAME_CAP, &n, thread_name, strlen(thread_name));
            } else {
                cap_start(&hook_rec, "<parallel>");
            }
        }
        cap_free(panic_cap);
        panic_cap = 0;
        hook_panic_end();
    }
#endif
    end_now(101);
}

static CX_COLD void par_panicked(void);

/* After a panic in the inner job `j`, on its owner: once its helpers have left, so every chunk
 * before the one that panicked has run, writes their output and that chunk's into the chunk
 * that opened `j`, and panics there. */
static CX_COLD void par_end_inner(par_job* j) {
    par_pool* p = j->pool;
    par_close(j);
    __atomic_fetch_and(&p->open, ~((cx_u64)1 << j->slot), __ATOMIC_RELEASE);
    par_drain(j);
    par_cur = j->up;
    par_chunk = j->up_chunk;
    par_owner = j->up_owner;
    par_buffered = 1;
    par_replay(j, __atomic_load_n(&j->panic, __ATOMIC_ACQUIRE) + 1);
    /* The first panic's text, which the frames between the loops go after. */
#ifdef CX_STATICLIB
    cap_par_take(j);
#else
    if (j->caught || __atomic_load_n(&hook_armed, __ATOMIC_ACQUIRE)) cap_par_take(j);
#endif
    /* None of these return, so each inner loop this thread has ended a panic in is on its stack. */
    fmt_to = 0;
    to_stderr = 1;
    if (panic_cap && panic_cap->quiet) cap_capture_trace(panic_cap, 3, ++par_ending);
    else cx_trace_write(panic_text, 3, ++par_ending);
    __atomic_fetch_and(&p->taken, ~((cx_u64)1 << j->slot), __ATOMIC_RELEASE);
    /* `isolate` in the chunk that opened the loop takes it there (CLX-535). */
    if (j->caught && catch_here()) lib_finish();
    par_panicked();
}

static CX_COLD void par_panicked(void) {
    par_job* j = par_cur;
    par_pool* p = j->pool;
    cx_u64 c = par_chunk;
    /* Kept before the job says a chunk panicked, so its owner finds it. */
    if (panic_cap) cap_par_keep(j, c);
    cx_u64 first = __atomic_load_n(&j->panic, __ATOMIC_ACQUIRE);
    while (c < first && !__atomic_compare_exchange_n(&j->panic, &first, c, 0, __ATOMIC_ACQ_REL, __ATOMIC_ACQUIRE)) {
    }
    if (par_owner) {
        if (j == &p->top) par_end_panic(p);
        par_end_inner(j);
    }
    /* A helper leaves the job, and its owner takes the panic from there. A thread helping an inner
     * job whose panics are caught goes back to helping, which leaves it (`par_help_once`), since
     * the loops around it may go on (CLX-535). */
    if (j != &p->top && j->caught) lib_jump();
    if (j == &p->top) __atomic_store_n(&par_mine->in, 0, __ATOMIC_RELEASE);
    else __atomic_fetch_sub(&j->active, 1, __ATOMIC_RELEASE);
    if (!par_worker) {
        /* The thread that owns the pool's top job, helping an inner job: the panic reaches the
         * top job through the inner job's owner, and this thread ends the program then. */
        while (__atomic_load_n(&p->top.panic, __ATOMIC_ACQUIRE) == PAR_NONE) par_yield();
        par_end_panic(p);
    }
    /* A worker goes back to waiting for loops, when the job's panics are caught; the top job's
     * owner gives the panic to the host, or to `isolate`. */
    if (j->caught) lib_jump();
    /* Otherwise a worker stops for good; the top job's owner ends the program. */
    for (;;) {
#ifdef _WIN32
        Sleep(INFINITE);
#else
        pause();
#endif
    }
}

static cx_u32 par_admit(par_pool* p, cx_u32 id, cx_u32* offered) {
    cx_u64 offer = __atomic_load_n(&p->offer, __ATOMIC_SEQ_CST);
    for (;;) {
        cx_u32 w = (cx_u32)(offer >> 32), slot = (cx_u32)offer;
        if (w == *offered || !slot || id >= __atomic_load_n(&p->offer_width, __ATOMIC_RELAXED) ||
            __atomic_load_n(&p->top.word, __ATOMIC_SEQ_CST) != w) return 0;
        if (__atomic_compare_exchange_n(&p->offer, &offer, offer - 1, 1, __ATOMIC_SEQ_CST, __ATOMIC_SEQ_CST)) {
            *offered = w;
            return slot;
        }
    }
}

/* Waits for a ticket or a slot offered to spinning workers. Checks again after
 * announcing a park, so a slot cannot be missed by both a spinner and its notifier. */
static cx_u32 par_wait(par_pool* p, par_line* line, cx_u32 seen, cx_u32 id, cx_u32* offered) {
    cx_u64 start = cx_clock_ns(), limit = __atomic_load_n(&p->spin, __ATOMIC_RELAXED);
    for (unsigned spins = 1; seen || *offered; spins++) {
        cx_u32 slot = par_admit(p, id, offered);
        if (slot || __atomic_load_n(&line->ticket, __ATOMIC_ACQUIRE) != seen) return slot;
        par_pause();
        if (spins % 64 == 0 && cx_clock_ns() - start > limit) break;
    }
    __atomic_store_n(&line->parked, 1, __ATOMIC_SEQ_CST);
    cx_u32 slot;
    while (!(slot = par_admit(p, id, offered)) && __atomic_load_n(&line->ticket, __ATOMIC_SEQ_CST) == seen) par_park(line, seen);
    __atomic_store_n(&line->parked, 0, __ATOMIC_RELAXED);
    return slot;
}

/* A worker's part of the top job `w` of `p`, which it has joined as `in`. */
typedef struct {
    par_pool* p;
    cx_u32 w;
    cx_u64 in;
    par_line* mine;
    cx_u32 ticket;
} par_turn;

static void par_take_turn(void* arg) {
    par_turn* t = (par_turn*)arg;
    par_depth = 1;
    cx_u64 ran = par_claim(&t->p->top, 0, 0);
    /* Release, so the owner sees what the chunks wrote. */
    __atomic_store_n(&t->mine->in, t->in + 1 + ran, __ATOMIC_RELEASE);
    par_help(t->p, t->mine, t->w, t->ticket, 0);
    par_depth = 0;
}

static void par_work(par_pool* p, cx_usize id, par_line* mine) {
    par_worker = 1;
    name_default("worker ", (cx_u64)id + 1);
    par_slot = (cx_u32)id + 1;
    par_mine = mine;
    cx_u32 seen = 0, offered = 0;
    for (;;) {
        cx_u32 slot = par_wait(p, mine, seen, (cx_u32)id, &offered);
        cx_u32 ticket = __atomic_load_n(&mine->ticket, __ATOMIC_SEQ_CST);
        if (__atomic_load_n(&p->stop, __ATOMIC_SEQ_CST)) break;
        if (!slot && ticket == seen) continue;
        if (!slot || ticket == offered || ticket == offered + 1) seen = ticket;
        if (!slot && !(seen & 1)) {
            par_depth = 1;
            par_help(p, mine, seen - 1, seen, 1);
            par_depth = 0;
            continue;
        }
        cx_u32 w = slot ? offered : seen;
        if (!slot && __atomic_load_n(&p->offer, __ATOMIC_SEQ_CST) >> 32 == w) continue;
        par_top_slot = slot ? slot : par_slot;
        cx_u64 in = (cx_u64)w << 32;
        __atomic_store_n(&mine->in, in, __ATOMIC_SEQ_CST);
        if (slot) __atomic_fetch_or(mine->active, mine->bit, __ATOMIC_SEQ_CST);
        if (__atomic_load_n(&p->top.word, __ATOMIC_SEQ_CST) == w) {
            par_turn t = {p, w, in, mine, seen};
            /* A chunk that panics comes back here when the job's panics are caught, and the worker
             * waits for the next loop, as the job's owner gives the panic to the host (CLX-407) or
             * to `isolate` (CLX-535). */
            if (p->top.caught) (void)lib_run(CATCH_WORKER, NULL, par_take_turn, &t);
            else par_take_turn(&t);
        }
        __atomic_store_n(&mine->in, 0, __ATOMIC_RELEASE);
        if (slot) __atomic_fetch_and(mine->active, ~mine->bit, __ATOMIC_SEQ_CST);
    }
    __atomic_fetch_sub(&p->alive, 1, __ATOMIC_SEQ_CST);
}

/* Only lines registered for this wave contribute to its completion or drain. */
static cx_u64 par_scan(par_pool* p, cx_u32 w, cx_usize workers, int sparse, int draining, int panic) {
    cx_u64 ran = 0;
    for (cx_usize base = 0; base < workers; base += 32) {
        cx_u32 active = sparse ? __atomic_load_n(p->lines[base]->active, __ATOMIC_SEQ_CST) : ~(cx_u32)0;
        while (active) {
            cx_usize k = base + (unsigned)__builtin_ctz(active);
            active &= active - 1;
            if (k >= workers) break;
            cx_u64 in = __atomic_load_n(&p->lines[k]->in, draining ? __ATOMIC_SEQ_CST : __ATOMIC_ACQUIRE);
            if (in >> 32 != w) continue;
            if (draining) {
                if (panic || !(cx_u32)in) return 1;
            } else if ((cx_u32)in) {
                ran += (cx_u32)in - 1;
            }
        }
    }
    return ran;
}

/* What a worker thread starts with. */
typedef struct {
    par_pool* p;
    cx_usize id;
    par_line* line;
} par_start;

static void par_begin(void* arg) {
    par_start s = *(par_start*)arg;
    free(arg);
    par_work(s.p, s.id, s.line);
}

#ifdef _WIN32
static DWORD WINAPI par_thread(LPVOID arg) {
    par_begin(arg);
    return 0;
}
#else
static void* par_thread(void* arg) {
    par_begin(arg);
    return 0;
}
#endif

/* The threads each loop on the main pool uses: the number of logical processors, unless
 * `set_workers` changed it. */
static cx_usize par_threads(void) {
    if (!par_main.target) par_main.target = cx_process_processors();
    return par_main.target;
}

/* For the parts of the runtime in other files, such as calx_net.c. */
int cx_in_parallel(void) { return par_depth; }

void cx_panic_text(const char* at, const char* message) {
    cx_panic_begin(at);
    panic_text(message);
    cx_panic_end();
}

/* Declared by std/thread.calx: whether the static library this thread works for has stopped, by a
 * panic or by `calx_shutdown`, since the thread started, or since the `@export_c` call it's in
 * began. Never in a program, which a panic ends (CLX-407). */
cx_bool cx_thread_stopping(void) {
    if (par_depth) {
        cx_panic_text("std.thread.stopping", "`stopping()` can't be asked inside a `parallel for`, since its answer depends on "
                                             "timing");
    }
#ifdef CX_STATICLIB
    cx_u32 run = lib_my_run ? lib_my_run : __atomic_load_n(&lib_runs, __ATOMIC_ACQUIRE);
    return run <= __atomic_load_n(&lib_stopped, __ATOMIC_SEQ_CST);
#else
    return 0;
#endif
}

/* --- catching panics (CLX-407, CLX-535) ----------------------------------------------------
 * A program ends when it panics, except inside std.panic's `isolate`. A static library is part of
 * its host's process, so a panic in it comes back to the host instead, as a panic in a Rust library
 * does to a host that catches it. Both work the same way:
 *
 * - The place to come back to is a `lib_catch`, marked with `setjmp` by `lib_run`, with what the
 *   thread's runtime state was there: what it prints into, its `parallel for` bookkeeping, its
 *   std.panic context and the runtime's locks it holds. A panic writes its message, context and
 *   trace into a `panic_capture` rather than standard error, and `longjmp`s back to the innermost
 *   point, which puts the state back. Nothing is dropped on the way: Calx has no unwinding, so what
 *   the panicking calls owned stays allocated, and a value they were changing may be half done.
 * - `isolate` runs code that can't have changed anything outside it: a closure that only reads
 *   what it captures, or a function given what it owns, with no `unsafe` (the checker sees to
 *   that). So what may be half done is only what that code made, which nothing will read again,
 *   and it's left allocated rather than dropped, since dropping a half-written value could free
 *   memory twice. Nothing outside is stopped, and the call gives the panic back as an error, in the
 *   shape the program's hook is given one (see "std.panic: a program's hook" above).
 * - A plugin's call, `cx_plugin_call` (CLX-74), catches as `isolate` does, but runs with every
 *   allocation on the thread taken from the plugin's heap (`cx_ph_cur`, calx_alloc.c), and resets
 *   the heap when it panics. So what the call made is freed after all, every block of it at once,
 *   with no value dropped, and a debug build's leak check still counts the program's blocks, as
 *   the call left none of them, unless the jump skipped a host callback allocating outside the
 *   heap. A point saves the heap the thread was in and puts it back. Fuel
 *   that runs out (`cx_fuel_out`) goes past any `isolate` inside the call to the call's own point,
 *   so code can't catch its budget running out and go on without one.
 * - A panic with one of the runtime's locks held, `cx_crit_depth`, would leave the lock held for
 *   good, so `isolate` doesn't catch it, and the program ends. So does a stack that overflows
 *   anywhere but in code compiled from Calx: in the runtime's C, or the system's, a lock may be
 *   held, or the runtime's own state half changed. Effects that aren't memory, such as what was
 *   written to a file, stay done.
 * - In a static library, each `@export_c` function calls its Calx function through
 *   `cx_staticlib_call`, which marks a point, so the call returns to C with its `on_panic` value, or
 *   its result type's zero. A thread `Thread.spawn` started has one where it starts, so a panic on it
 *   ends that thread, and `join` returns. A panic that reaches one of these points stops the
 *   library: later calls into it return at once, without running, until the host shuts it down and
 *   starts it again, with `calx_shutdown` and `calx_init`. Its threads are told: a queue's `wait`
 *   gives `none` to a thread of a run that has stopped, and std.thread's `stopping()` says so, but
 *   each runs until it ends by itself, since nothing can stop a thread safely from outside. The
 *   host hears of each such panic through the hook it gave `calx_on_panic`, on the thread that
 *   panicked, or, without one, it's written to standard error, as a program's is. `calx_panicked`
 *   gives the first, the one that stopped the library, until the next `calx_init`. A stack that
 *   overflows isn't a panic there: `calx_init` leaves the handlers for such faults to the host,
 *   whose own, such as Rust's, are for the whole process.
 * - A plugin library bound to a program (CLX-623, "plugins bound to their host" below) whose call
 *   came from inside the program's `isolate` or plugin's call marks a `CATCH_HOST` point instead.
 *   A panic there doesn't stop the library: the text is kept, the point puts the library's state
 *   back, and then the program takes the text and jumps to its own point, past the library's C
 *   frame, as if its own code had panicked. Fuel that runs out goes past the library's `isolate`s
 *   to that point, since the budget is the program's.
 * - A `parallel for` whose panics are caught (`par_job.caught`) has points of its own: a worker has
 *   one where it takes its part of a loop, and goes back to waiting for loops, and a thread helping
 *   an inner loop has one around each turn, and goes back to helping, as the loop's owner gives the
 *   panic to the point outside the loop, once the iterations before it have run. */

#include <setjmp.h>

#ifdef _WIN32
#define LIB_SETJMP(b) setjmp(b)
#define LIB_LONGJMP(b) longjmp(b, 1)
#else
/* Without saving the signal mask, which would be a call to the system on every call in. A stack
 * that overflowed comes back from its handler with its signal blocked, which `lib_run` unblocks
 * then (`catch_signal`). */
#define LIB_SETJMP(b) _setjmp(b)
#define LIB_LONGJMP(b) _longjmp(b, 1)
#endif

/* Active bound plugin calls on this thread, innermost last, so a jump past one calls its
 * `abandon` to put its state back (CLX-623). Past the limit, `host_plug_overflow` counts
 * untracked calls, and no catch may jump past them. */
#define HOST_PLUG_MAX 64
typedef struct {
    void (*abandon)(void);
    void* outer_heap;
    void* heap;
    cx_i64* meter;
    const cx_i64* reserved_ticks;
    const cx_i64* budget;
    cx_i64 initial, given, accounted;
    int callback;
} host_activation;
static _Thread_local host_activation host_plugs[HOST_PLUG_MAX];
static _Thread_local cx_u32 host_plug_depth;
static _Thread_local cx_u32 host_plug_overflow;
/* Host callbacks switch allocation, not execution. Count switches separately
 * so a catch knows whether it skipped a frame using program memory. */
static _Thread_local cx_u32 host_callbacks;

int cx_in_plugin(void) {
    return cx_ph_cur || host_callbacks || (host_plug_depth && fuel_given >= 0);
}

/* Convert the current local balance back to the bound export's balance. */
static cx_i64 activation_left(const host_activation* a, cx_i64 local) {
    if (a->given < 0) return CX_FUEL_NONE;
    cx_i64 held = a->reserved_ticks ? *a->reserved_ticks : 0;
    cx_i64 limit = a->initial - a->accounted;
    return local >= limit - held ? limit : local + held;
}

enum { CALLBACK_NONE, CALLBACK_HEAP_ONLY, CALLBACK_ACTIVE, CALLBACK_HOST };

/* Every C callback spends the plugin's live balance, even if it keeps the plugin
 * heap. Otherwise ordinary and host callbacks can spend the same ticks twice. */
int cx_callback_enter(cx_bool host) {
    if (!host_plug_depth && !host_plug_overflow) return CALLBACK_NONE;
    if (host_plug_overflow) {
        if (!host) return CALLBACK_NONE;
        cx_panic_text("<plugin>", "too many nested plugin calls for a host callback");
    }
    host_activation* a = &host_plugs[host_plug_depth - 1];
    if (cx_ph_cur != a->heap) return CALLBACK_NONE;
    if (a->callback) {
        /* A host callback reached through another C wrapper already shares its
         * counter. Only the heap needs switching for this inner wrapper. */
        if (!host || !cx_ph_cur) return CALLBACK_NONE;
        host_callbacks++;
        cx_ph_cur = NULL;
        return CALLBACK_HEAP_ONLY;
    }
    if (a->meter && a->budget) {
        if (*a->budget >= 0) {
            fuel_given = *a->budget;
            /* Deduct independent host work since the last handoff, not the
             * ticks already reflected in both counters. */
            cx_i64 host_spent = a->given < 0 ? 0 : a->initial - a->accounted - cx_fuel;
            if (host_spent < 0) host_spent = 0;
            cx_fuel = *a->meter > host_spent ? *a->meter - host_spent : 0;
        }
    } else if (fuel_given >= 0) {
        if (host) cx_panic_text("<plugin>", "rebuild the plugin to use metered host callbacks");
        return CALLBACK_NONE;
    }
    a->callback = 1;
    if (host && cx_ph_cur) {
        host_callbacks++;
        cx_ph_cur = NULL;
        return CALLBACK_HOST;
    }
    return CALLBACK_ACTIVE;
}

void cx_callback_leave(int activation) {
    if (activation == CALLBACK_NONE) return;
    host_activation* a = &host_plugs[host_plug_depth - 1];
    cx_ph_cur = a->heap;
    if (activation == CALLBACK_HOST || activation == CALLBACK_HEAP_ONLY) host_callbacks--;
    if (activation == CALLBACK_HEAP_ONLY) return;
    a->callback = 0;
    if (a->meter && a->budget && *a->budget >= 0) *a->meter = cx_fuel;
    fuel_given = a->given;
    cx_fuel = activation_left(a, cx_fuel);
    if (a->given >= 0) a->accounted = a->initial - cx_fuel;
}

typedef struct trace_raw trace_raw;
typedef struct sym_frame sym_frame;
struct sym_frame {
    sym_frame* prev;
    trace_raw* raw;
    char* buf;
    char* prev_out_buf;
    size_t prev_out_cap;
    size_t* prev_out_len;
};
static _Thread_local sym_frame* sym_top;
static void trace_raw_unwind_to(sym_frame* target);
#ifdef CX_PLUGIN
static cx_u64 trace_host_gen_seq;
static _Thread_local cx_u64 trace_host_gen;
static void cx_panic_trace_purge_host_gen(cx_u64 gen);
#endif

/* The thread's runtime state saved at a catch point or bound plugin call, and put back when a
 * panic jumps back to it or unwinds past it. */
typedef struct {
    cx_String* fmt_to;
    int to_stderr, par_buffered, par_depth, par_owner, par_ending, crit;
    par_job* par_cur;
    cx_u64 par_chunk;
    par_pool* par_home;
    par_pool* par_taken;
    cx_u32 par_slot;
#ifdef CX_STATICLIB
    cx_u32 run;
#endif
#ifdef CX_PLUGIN
    cx_i64 fuel_reserved;
#endif
    /* std.panic's context, which a panic leaves as it was. */
    const ctx_stack* ctx_outer;
    cx_u32 ctx_outer_depth, ctx_depth;
    /* The plugin heap the thread was in, and its fuel and stack floor (CLX-74, CLX-6). */
    void* heap;
    cx_u64 ph_copying;
    int ph_copying_reset;
    cx_i64 fuel_given;
    cx_usize stack_floor;
    /* Bound plugin calls active on this thread at the point (CLX-623). */
    cx_u32 host_plug_depth;
    cx_u32 host_plug_overflow;
    cx_u32 host_callbacks;
    sym_frame* sym_top;
} lib_state;

/* Where a panic on this thread comes back to, innermost first, with what the thread's runtime
 * state was there, which is put back as it does. */
typedef struct lib_catch {
    jmp_buf jb;
    struct lib_catch* outer;
    int kind;         /* `CATCH_ISOLATE` and the rest, declared before `par_help_once` */
    const char* name; /* the `@export_c` function's, or null */
    lib_state state;
} lib_catch;

/* Whether a point catches as `isolate` does: its own, or a plugin's call's. */
static inline int catch_isolating(const lib_catch* k) { return k->kind == CATCH_ISOLATE || k->kind == CATCH_PLUGIN; }

static _Thread_local lib_catch* lib_top;
/* The plugin heap whose result is being copied out after its call returned, so a panic during the
 * copy still resets and releases it. */
static _Thread_local cx_u64 ph_copying;
static _Thread_local int ph_copying_reset;
/* The panic `isolate` last caught on this thread, until std.panic has taken it. */
static _Thread_local panic_capture* catch_caught;
/* The panic being written came from a stack that overflowed, whose handler's signal is still
 * blocked; and one that overflowed where it can't be caught, which ends the program. */
static _Thread_local int catch_signal, catch_off;
#ifdef CX_PLUGIN
/* In a plugin library (CLX-623): a panic on its way to the program the library is bound to, from
 * `lib_finish` to `plug_call`, and whether it was the program's fuel running out. */
static _Thread_local panic_capture* plug_forward;
static _Thread_local int plug_out_of_fuel;
#endif

static void par_give(par_pool* p);

/* Ends the process after a panic whose text can't be kept, or one inside another's. */
static CX_COLD void lib_give_up(const char* at, const char* why) {
    fprintf(stderr, "panic at %s: %s\n", at, why);
    fflush(stderr);
    end_now(101);
}

static void lib_panic_begin(const char* at) {
    if (panic_cap) {
        /* Something the first panic's message called panicked too. */
        lib_give_up(at, "it panicked while it was saying why it panicked");
    }
    /* Disarm fuel and the stack floor while the panic's message is formatted, so a `Display.show`
     * built with `--fuel` can't re-enter the panic path; `lib_run` restores them when it catches. */
    cx_fuel_disarm();
    fuel_given = -1;
    cx_stack_floor = 0;
    panic_cap = cap_new(at);
    if (!panic_cap) lib_give_up(at, "out of memory, as the panic was caught");
    panic_cap->quiet = 1;
}

static void lib_trace_begin(void) { panic_cap->part = 2; }

/* The innermost point is `isolate`'s, and in the chunk of a `parallel for` this thread is running,
 * or outside one if it's in none, so a panic here comes back to it. */
static int catch_here(void) {
    lib_catch* k = lib_top;
    return k && catch_isolating(k) && k->state.host_plug_overflow == host_plug_overflow &&
           k->state.par_cur == par_cur && (!par_cur || k->state.par_chunk == par_chunk);
}

/* Whether a point on this thread takes a panic now, in a program: `isolate`'s, where it is or at
 * the end of the loops it's around. */
static int catch_takes(void) {
    if (catch_off || !lib_top) return 0;
    if (lib_top->state.host_plug_overflow < host_plug_overflow) return 0;
    if (par_cur) return par_cur->caught || catch_here();
    return catch_isolating(lib_top);
}

/* Whether a job opened now has its panics caught: always in a static library; in a program when
 * `isolate` is where it opens, or the chunk it opens in is of a job whose are. */
static int catch_job(void) {
#ifdef CX_STATICLIB
    return 1;
#else
    if (par_cur) return par_cur->caught || catch_here();
    return catch_here();
#endif
}

#ifndef CX_STATICLIB
#ifdef _WIN32
/* Takes `c` from the function `pc` is in to its caller, and gives where that goes on, or 0 for a
 * function with no unwind data. `module` is where the file the function is in was loaded. */
static uintptr_t overflow_caller(uintptr_t pc, CONTEXT* c, DWORD64* module) {
    PRUNTIME_FUNCTION fn = RtlLookupFunctionEntry((DWORD64)pc, module, NULL);
    if (!fn) return 0;
    void* data;
    DWORD64 frame;
    RtlVirtualUnwind(UNW_FLAG_NHANDLER, *module, (DWORD64)pc, fn, c, &data, &frame, NULL);
#if defined(_M_ARM64) || defined(__aarch64__)
    return (uintptr_t)c->Pc;
#else
    return (uintptr_t)c->Rip;
#endif
}
#elif defined(__APPLE__) && defined(__aarch64__)
/* The instruction before the one the faulting function returns to, if it has made no call yet. */
static uintptr_t overflow_caller(void* context) {
    ucontext_t* u = (ucontext_t*)context;
#ifdef __darwin_arm_thread_state64_get_lr
    uintptr_t lr = (uintptr_t)__darwin_arm_thread_state64_get_lr(u->uc_mcontext->__ss);
#else
    uintptr_t lr = (uintptr_t)u->uc_mcontext->__ss.__lr;
#endif
    return lr >= 4 ? lr - 4 : 0;
}

/* The thread's frame pointer: where the faulting function kept its caller's and where it returns
 * to, or its caller did if it hasn't yet. */
static const uintptr_t* overflow_frame(void* context) {
    ucontext_t* u = (ucontext_t*)context;
#ifdef __darwin_arm_thread_state64_get_fp
    return (const uintptr_t*)__darwin_arm_thread_state64_get_fp(u->uc_mcontext->__ss);
#else
    return (const uintptr_t*)u->uc_mcontext->__ss.__fp;
#endif
}
#endif

/* Whether `pc` is in one of the runtime's inline functions, called from Calx code or from another of
 * them that is. A debug build doesn't inline them, but they're as much a part of the Calx that calls
 * them there: where a stack ends is chance, and in one test it was in the check of an index 1 time in
 * 25 (CLX-760). */
static int overflow_in_inline(uintptr_t pc, void* context) {
    if (!context || !cx_trace_inline_pc(pc)) return 0;
#if defined(_WIN32)
    CONTEXT c = *(CONTEXT*)context;
    DWORD64 module = 0, first = 0;
    for (int i = 0; i < 8; i++) {
        uintptr_t to = overflow_caller(pc, &c, &module);
        if (!to) return 0;
        if (i == 0) first = module;
        DWORD64 its = 0;
        if (!RtlLookupFunctionEntry((DWORD64)to, &its, NULL) || its != first) return 0;
        if (cx_trace_calx_pc(to - 1)) return 1;
        if (!cx_trace_inline_pc(to - 1)) return 0;
        pc = to;
    }
    return 0;
#elif defined(__APPLE__) && defined(__aarch64__)
    /* By hand, as the system's unwinder takes each function to have made its frame already. */
    uintptr_t call = overflow_caller(context);
    const uintptr_t* fp = overflow_frame(context);
    for (int i = 0; i < 8; i++) {
        if (cx_trace_calx_pc(call)) return 1;
        if (!cx_trace_inline_pc(call)) return 0;
        if (fp && fp[1] == call + 4) fp = (const uintptr_t*)fp[0];
        if (!fp || fp[1] < 4) return 0;
        call = fp[1] - 4;
        fp = (const uintptr_t*)fp[0];
    }
    return 0;
#else
    void* frames[64];
    int n = cx_trace_capture(frames, 64), i = 0;
    while (i < n && (uintptr_t)frames[i] != pc) i++;
    for (i++; i < n; i++) {
        uintptr_t call = (uintptr_t)frames[i] - 1;
        if (cx_trace_calx_pc(call)) return 1;
        if (!cx_trace_inline_pc(call)) return 0;
    }
    return 0;
#endif
}

/* Whether the faulting instruction `pc` is in code compiled from Calx, with the runtime's inline
 * functions it calls, or in the compiler's stack-probe helper (`__chkstk` / `___chkstk_darwin`)
 * called from a Calx function's prologue. */
static int overflow_is_calx(uintptr_t pc, void* context) {
    if (!pc) return 0;
    if (cx_trace_calx_pc(pc) || overflow_in_inline(pc, context)) return 1;
#if defined(_WIN32)
    if (context && cx_trace_is_chkstk(pc)) {
        CONTEXT c = *(CONTEXT*)context;
        DWORD64 module = 0;
        uintptr_t caller = overflow_caller(pc, &c, &module);
        if (caller) caller--;
#if defined(_M_ARM64) || defined(__aarch64__)
        else if (c.Lr) {
            caller = (uintptr_t)c.Lr - 1;
        }
#else
        else {
            /* mingw-w64's `___chkstk_ms` has no unwind data. It pushes rcx, then rax, then touches
             * the pages, so its return address is above as many of the two as it has pushed. */
            int op = *(const unsigned char*)pc;
            caller = ((const uintptr_t*)c.Rsp)[op == 0x51 ? 0 : op == 0x50 ? 1 : 2] - 1;
        }
#endif
        if (caller) return cx_trace_calx_pc(caller);
    }
#elif defined(__APPLE__) && defined(__aarch64__)
    if (context && cx_trace_is_chkstk(pc)) return cx_trace_calx_pc(overflow_caller(context));
#endif
    return 0;
}
#endif

/* A stack overflowed at `pc`, in the handler: the panic is caught if `isolate` would take it, no
 * lock of the runtime's is held, and the instruction is in code compiled from Calx, by its line.
 * Otherwise it ends the program, as it does outside `isolate`. */
static void catch_overflow(uintptr_t pc, void* context) {
#ifndef CX_STATICLIB
    if (catch_takes() && !cx_crit_depth && overflow_is_calx(pc, context)) {
        catch_signal = 1;
        return;
    }
    catch_off = 1;
#else
    (void)pc;
    (void)context;
#endif
}

#ifdef CX_STATICLIB
/* What the header gives the host. */
typedef struct calx_panic {
    const char* message;
    const char* location;
    const char* trace;
    const char* function;
    const char* context;
} calx_panic;

/* A panic's context as text, a `while:` line for each frame. */
#define LIB_CONTEXT (CTX_LIST * (16 + CTX_TEXT + CTX_VALUES * 21) + 48)

/* The host's hook, and the panic that stopped the library, under `lib_lock`. */
static int lib_lock;
static void (*lib_hook)(void* ctx, const calx_panic* panic);
static void* lib_hook_ctx;
static int lib_has_first;
static calx_panic lib_first;
static char lib_first_at[CAP_AT], lib_first_message[CAP_MESSAGE], lib_first_trace[CAP_TRACE], lib_first_function[CAP_AT],
    lib_first_context[LIB_CONTEXT];

/* `ctx_lines` into `lib_context_to`. */
static _Thread_local char* lib_context_to;
static _Thread_local size_t lib_context_len;

static void lib_context_line(const char* s) { cap_text(lib_context_to, LIB_CONTEXT, &lib_context_len, s, strlen(s)); }

static void lib_context_text(char* to, const ctx_list* l) {
    to[0] = 0;
    lib_context_to = to;
    lib_context_len = 0;
    ctx_lines(lib_context_line, l);
    lib_context_to = 0;
}

static void lib_lock_take(void) {
    while (__atomic_exchange_n(&lib_lock, 1, __ATOMIC_ACQUIRE)) CX_SPIN_PAUSE();
}

static void lib_lock_give(void) { __atomic_store_n(&lib_lock, 0, __ATOMIC_RELEASE); }

static void lib_forget_panic(void) {
    lib_lock_take();
    __atomic_store_n(&lib_has_first, 0, __ATOMIC_RELEASE);
    lib_lock_give();
}

static void lib_copy(char* to, size_t cap, const char* s) {
    size_t n = 0;
    to[0] = 0;
    if (s) cap_text(to, cap, &n, s, strlen(s));
}

/* Gives the host a panic: kept as the one that stopped the library if it's the first of the
 * current run, then to the hook, or to standard error. */
static void lib_deliver(panic_capture* c, const char* function, int fatal) {
    cap_symbolize(c);
    char* context = (char*)malloc(LIB_CONTEXT);
    if (context) lib_context_text(context, &c->context);
    calx_panic p = {c->message, c->at, c->trace, function, context ? context : ""};
    int first = 0;
    lib_lock_take();
    cx_u32 runs = __atomic_load_n(&lib_runs, __ATOMIC_ACQUIRE);
    cx_u32 mine = lib_my_run ? lib_my_run : runs;
    if (mine == runs && __atomic_load_n(&rt_state, __ATOMIC_ACQUIRE) == 1) {
        lib_copy(lib_first_at, CAP_AT, c->at);
        lib_copy(lib_first_message, CAP_MESSAGE, c->message);
        lib_copy(lib_first_trace, CAP_TRACE, c->trace);
        lib_copy(lib_first_function, CAP_AT, function);
        lib_copy(lib_first_context, LIB_CONTEXT, p.context);
        lib_first.location = lib_first_at;
        lib_first.message = lib_first_message;
        lib_first.trace = lib_first_trace;
        lib_first.function = function ? lib_first_function : NULL;
        lib_first.context = lib_first_context;
        __atomic_store_n(&lib_has_first, 1, __ATOMIC_RELEASE);
        __atomic_store_n(&lib_ever_panicked, 1, __ATOMIC_RELEASE);
        __atomic_store_n(&rt_state, 3, __ATOMIC_RELEASE);
        first = 1;
    }
    void (*hook)(void*, const calx_panic*) = lib_hook;
    void* ctx = lib_hook_ctx;
    lib_lock_give();
    if (first) lib_tell_threads();
    if (hook) {
        hook(ctx, &p);
    } else {
        flush_out();
        fprintf(stderr, "panic at %s: %s\n%s%s", c->at, c->message, p.context, c->trace);
        fflush(stderr);
    }
    free(context);
    if (fatal) {
        flush_out();
        fflush(stderr);
        end_now(101);
    }
}
#endif

/* Back to the innermost place a panic on this thread comes back to. */
#ifdef __APPLE__
/* On macOS, the place in `catch_return` a jump out of a stack overflow's handler goes to first, and
 * the point it was for. */
static _Thread_local jmp_buf* catch_back;
static _Thread_local lib_catch* catch_back_to;
#endif

static CX_COLD void lib_jump(void) {
    lib_catch* k = lib_top;
    if (!k) lib_give_up("<runtime>", "a thread with nowhere to go back to panicked");
#ifdef __APPLE__
    if (catch_back) {
        jmp_buf* b = catch_back;
        catch_back = 0;
        catch_back_to = k;
        LIB_LONGJMP(*b);
    }
#endif
    lib_top = k->outer;
    LIB_LONGJMP(k->jb);
    __builtin_unreachable();
}

#ifdef __APPLE__
/* Where a caught stack overflow's handler returns to, on the thread's own stack: the jump. */
static CX_COLD void catch_resume(void) { lib_jump(); }

/* A stack overflow `isolate` catches, on macOS and iOS, in its handler, with the context the
 * handler was given. Darwin marks a thread as on its signal stack until the handler returns, so a
 * jump out of the handler would leave it marked, and the next overflow, with nowhere to be handled,
 * would end the program with SIGILL. So the panic is written here, on the signal stack, to the
 * jump, which comes back here instead; then the handler returns, to `catch_resume`, on the
 * thread's stack between the point it jumps to and where it overflowed, and that jumps. Returning
 * puts back the signal mask too. Gives 0 if `isolate` doesn't catch it. */
static int catch_return(void* context) {
    if (!catch_signal) return 0;
    jmp_buf back;
    catch_back = &back;
    if (!LIB_SETJMP(back)) overflow_panic();
    ucontext_t* u = (ucontext_t*)context;
    uintptr_t top = (uintptr_t)catch_back_to;
#if defined(__aarch64__)
#ifdef __darwin_arm_thread_state64_get_sp
    uintptr_t low = (uintptr_t)__darwin_arm_thread_state64_get_sp(u->uc_mcontext->__ss);
#else
    uintptr_t low = (uintptr_t)u->uc_mcontext->__ss.__sp;
#endif
    uintptr_t sp = (low + (top - low) / 2) & ~(uintptr_t)15;
#ifdef __darwin_arm_thread_state64_set_sp
    __darwin_arm_thread_state64_set_sp(u->uc_mcontext->__ss, sp);
    __darwin_arm_thread_state64_set_pc_fptr(u->uc_mcontext->__ss, catch_resume);
    __darwin_arm_thread_state64_set_lr_fptr(u->uc_mcontext->__ss, catch_resume);
    __darwin_arm_thread_state64_set_fp(u->uc_mcontext->__ss, 0);
#else
    u->uc_mcontext->__ss.__sp = sp;
    u->uc_mcontext->__ss.__pc = (uintptr_t)catch_resume;
    u->uc_mcontext->__ss.__lr = (uintptr_t)catch_resume;
    u->uc_mcontext->__ss.__fp = 0;
#endif
#else
    uintptr_t low = (uintptr_t)u->uc_mcontext->__ss.__rsp;
    /* As a call leaves it: 8 bytes past a 16-byte boundary. */
    uintptr_t sp = ((low + (top - low) / 2) & ~(uintptr_t)15) - 8;
    u->uc_mcontext->__ss.__rsp = sp;
    u->uc_mcontext->__ss.__rip = (uintptr_t)catch_resume;
    u->uc_mcontext->__ss.__rbp = 0;
#endif
    /* The mask comes back as the handler returns. */
    catch_signal = 0;
    return 1;
}
#endif

/* Text that may have been cut short in the middle of a rune, or a path that isn't UTF-8, made
 * UTF-8 for std.panic's `String`s, with `?` for each byte that isn't. */
static void catch_utf8(char* s, size_t n) {
    for (size_t i = 0; i < n;) {
        size_t len = 0;
        for (size_t k = 1; k <= 4 && i + k <= n; k++) {
            if (cx_utf8_valid((const cx_u8*)s + i, k)) {
                len = k;
                break;
            }
        }
        if (len) {
            i += len;
        } else {
            s[i++] = '?';
        }
    }
}

/* The end of a panic on this thread: back to `isolate`, which gives it as an error, or, in a
 * static library, the host hears of it, and the thread goes back to where it came into the
 * library. */
static CX_COLD void lib_finish(void) {
    panic_capture* c = panic_cap;
    panic_cap = 0;
    lib_catch* k = lib_top;
    /* Fuel that ran out goes to the plugin's call that was given it, past any `isolate` inside, or
     * to the innermost point when there's none (CLX-6). */
    if (fuel_ran_out) {
        lib_catch* p = k;
        while (p && p->kind == CATCH_ISOLATE) p = p->outer;
        if (p && p->kind == CATCH_PLUGIN) lib_top = k = p;
#ifdef CX_PLUGIN
        /* In a plugin library, fuel the host gave runs out at the point its call came in by
         * (CLX-623). */
        else if (p && (p->kind == CATCH_HOST || p->kind == CATCH_LIBRARY)) {
            lib_top = k = p;
            fuel_ran_out = 0;
            if (p->kind == CATCH_HOST) plug_out_of_fuel = 1;
        }
#endif
        else fuel_ran_out = 0;
    }
#ifdef CX_STATICLIB
    /* With one of the runtime's locks held, the lock would stay held, so the library's own point
     * takes it, which stops the library. */
    while (k && catch_isolating(k) && cx_crit_depth) k = k->outer;
    if (k && k->state.host_plug_overflow < host_plug_overflow) {
        lib_deliver(c, k->name, 1);
    }
#ifdef CX_PLUGIN
    /* A panic the program the library is bound to catches: kept for `plug_call`, which gives it
     * to the program from the point, and the library goes on (CLX-623). */
    if (k && k->kind == CATCH_HOST && !cx_crit_depth) {
        lib_top = k;
        plug_forward = c;
        if (!k->state.heap) __atomic_store_n(&catch_ever, 1, __ATOMIC_RELEASE);
        lib_jump();
    }
#endif
    if (!k || !catch_isolating(k)) {
        lib_top = k;
        lib_deliver(c, k ? k->name : NULL, !k);
        cap_free(c);
        lib_jump();
    }
#else
    if (!k || !catch_isolating(k) || k->state.host_plug_overflow < host_plug_overflow) {
        lib_give_up(c->at, c->message);
    }
#endif
    catch_utf8(c->at, strlen(c->at));
    catch_utf8(c->message, c->message_len);
    catch_utf8(c->trace, c->trace_len);
    cap_free(catch_caught);
    catch_caught = c;
    /* What the code made since the point is left allocated, unless it was all in a plugin's heap,
     * which is reset or freed as a whole. */
    if (!k->state.heap || host_callbacks > k->state.host_callbacks) {
        __atomic_store_n(&catch_ever, 1, __ATOMIC_RELEASE);
    }
    lib_jump();
}

static void catch_fatal_line(const char* s) { fputs(s, stderr); }

/* A panic `isolate` would catch, but that holds a lock of the runtime's: it ends the program, with
 * its text written from what was kept, which takes no lock. */
static CX_COLD void catch_fatal_end(void) {
    panic_capture* c = panic_cap;
    panic_cap = 0;
    take_exit();
    if (!out_held) flush_out();
    fprintf(stderr, "panic at %s: %s\n", c->at, c->message);
    ctx_lines(catch_fatal_line, &c->context);
    fputs(c->trace, stderr);
    fflush(stderr);
    end_now(101);
}

static void lib_save(lib_state* s) {
    s->fmt_to = fmt_to;
    s->to_stderr = to_stderr;
    s->par_buffered = par_buffered;
    s->par_depth = par_depth;
    s->par_owner = par_owner;
    s->par_ending = par_ending;
    s->crit = cx_crit_depth;
    s->par_cur = par_cur;
    s->par_chunk = par_chunk;
    s->par_home = par_home;
    s->par_taken = par_taken;
    s->par_slot = par_slot;
#ifdef CX_STATICLIB
    s->run = lib_my_run;
#endif
    s->ctx_outer = my_ctx.outer;
    s->ctx_outer_depth = my_ctx.outer_depth;
    s->ctx_depth = my_ctx.depth;
    s->heap = cx_ph_cur;
    s->ph_copying = ph_copying;
    s->ph_copying_reset = ph_copying_reset;
    s->fuel_given = fuel_given;
#ifdef CX_PLUGIN
    s->fuel_reserved = fuel_reserved;
#endif
    s->stack_floor = cx_stack_floor;
    s->host_plug_depth = host_plug_depth;
    s->host_plug_overflow = host_plug_overflow;
    s->host_callbacks = host_callbacks;
    s->sym_top = sym_top;
}

static void lib_restore(const lib_state* s) {
    trace_raw_unwind_to(s->sym_top);
    /* A stack that overflowed: its handler's signal is unblocked, or on Windows, the page that
     * catches the next overflow is put back. */
    if (catch_signal) {
        catch_signal = 0;
#ifdef _WIN32
        _resetstkoflw();
#else
        sigset_t sigs;
        sigemptyset(&sigs);
        sigaddset(&sigs, SIGSEGV);
        sigaddset(&sigs, SIGBUS);
        pthread_sigmask(SIG_UNBLOCK, &sigs, NULL);
#endif
    }
    my_ctx.outer = s->ctx_outer;
    my_ctx.outer_depth = s->ctx_outer_depth;
    my_ctx.depth = s->ctx_depth;
    cx_ph_cur = s->heap;
    if (ph_copying && ph_copying != s->ph_copying) cx_ph_leave(ph_copying, ph_copying_reset);
    ph_copying = s->ph_copying;
    ph_copying_reset = s->ph_copying_reset;
    cx_fuel_restore();
    fuel_given = s->fuel_given;
#ifdef CX_PLUGIN
    fuel_reserved = s->fuel_reserved;
#endif
    cx_stack_floor = s->stack_floor;
    /* A program's pool the panicking loop ran on is free again. */
    if (par_taken && par_taken != s->par_taken) par_give(par_taken);
    fmt_to = s->fmt_to;
    to_stderr = s->to_stderr;
    par_buffered = s->par_buffered;
    par_depth = s->par_depth;
    par_owner = s->par_owner;
    par_ending = s->par_ending;
    cx_crit_depth = s->crit;
    par_cur = s->par_cur;
    par_chunk = s->par_chunk;
    par_home = s->par_home;
    par_taken = s->par_taken;
    par_slot = s->par_slot;
#ifdef CX_STATICLIB
    lib_my_run = s->run;
#endif
    host_plug_overflow = s->host_plug_overflow;
    host_callbacks = s->host_callbacks;
    while (host_plug_depth > s->host_plug_depth) {
        host_activation* a = &host_plugs[--host_plug_depth];
        if (a->callback) cx_fuel = activation_left(a, cx_fuel);
        else if (a->meter && *a->meter >= 0) {
            cx_i64 left = activation_left(a, *a->meter);
            if (left < cx_fuel) cx_fuel = left;
        }
        a->abandon();
    }
}

/* Runs `run(args)`, coming back here if it panics: 1 if it returned, 0 if it panicked. */
static int lib_run(int kind, const char* name, void (*run)(void*), void* args) {
    lib_catch k;
    k.outer = lib_top;
    k.kind = kind;
    k.name = name;
    lib_save(&k.state);
    if (LIB_SETJMP(k.jb)) {
        lib_restore(&k.state);
        return 0;
    }
    lib_top = &k;
    run(args);
    lib_top = k.outer;
    return 1;
}

cx_bool cx_isolate(void (*run)(void*), void* arg) { return (cx_bool)lib_run(CATCH_ISOLATE, NULL, run, arg); }

/* The host owns the table. Borrow it only around run, never during copy-out or a nested call. */
typedef struct {
    const cx_i64* words;
    cx_bool loading;
} registration_scope;
static _Thread_local registration_scope registration;

static cx_i64 host_registration(cx_u32 op, cx_u32 index, cx_i64 value) {
    const cx_i64* words = registration.words;
    if (!words || index >= 256) return 0;
    cx_u64 bit = (cx_u64)1 << (index % 64);
    cx_bool present = ((cx_u64)words[index / 64] & bit) != 0;
    if (op == 1) return present;
    if (op == 2) return present ? words[4 + index] : 0;
    if (op != 0 || !registration.loading || present) return 0;
    /* Only Slots.start supplies a mutable, unpublished table. */
    cx_i64* writable = (cx_i64*)words;
    writable[4 + index] = value;
    writable[index / 64] |= (cx_i64)bit;
    return 1;
}

/* A plugin's call (CLX-74, CLX-6): `run(arg)` in `heap`, with a budget of `fuel` ticks, or the
 * thread's own when `fuel` is negative or more than it has left, so a call inside another's can't
 * outlast it. What the call spends comes off what the thread had. When `copy` is given and the
 * call returns, `copy(arg)` copies its result into the outer memory while `heap` is still held;
 * `reset` or a panic resets `heap` before releasing it. */
static cx_bool plugin_call(cx_u64 heap, cx_i64 fuel, void (*run)(void*), void (*copy)(void*), void* arg, cx_bool reset,
                           registration_scope scope) {
    if (!heap) cx_panic_text("<plugin>", "a plugin's call was given no heap");
    if (!cx_ph_enter(heap)) {
        cx_panic_text("<plugin>", "a plugin's heap can run one call at a time; this one is already running a call");
    }
    void* was = cx_ph_cur;
    cx_String* fmt_was = fmt_to;
    fmt_to = 0;
    cx_i64 outer = cx_fuel, outer_given = fuel_given;
    int tighter = fuel >= 0 && (outer_given < 0 || fuel < outer);
    cx_i64 budget = tighter ? fuel : outer;
#ifdef CX_PLUGIN
    cx_i64 reserved_was = fuel_reserved;
    if (tighter && outer_given >= 0) fuel_reserved += outer - budget;
#endif
    cx_fuel = budget;
    poll_later();
    if (tighter) fuel_given = fuel;
    cx_usize floor_was = cx_stack_floor, end = stack_end();
    if (end && end + CX_PLUGIN_STACK_ROOM > floor_was) cx_stack_floor = end + CX_PLUGIN_STACK_ROOM;
    cx_ph_cur = (void*)(uintptr_t)heap;
    registration_scope previous = registration;
    registration = scope;
    int ok = lib_run(CATCH_PLUGIN, NULL, run, arg);
    registration = previous;
    cx_ph_cur = was;
    fmt_to = fmt_was;
    cx_stack_floor = floor_was;
    cx_i64 spent = budget - cx_fuel;
    /* Exhaustion zeroes the active counter. A callback unwinding from a
     * tighter plugin-local call may already have restored the outer reserve. */
    fuel_ran_out = 0;
    if (spent < 0) spent = 0;
    cx_fuel = outer_given < 0 ? CX_FUEL_NONE : (outer > spent ? outer - spent : 0);
    poll_later();
    fuel_given = outer_given;
#ifdef CX_PLUGIN
    fuel_reserved = reserved_was;
#endif
    if (ok && copy) {
        cx_u64 copying_was = ph_copying;
        int reset_was = ph_copying_reset;
        ph_copying = heap;
        ph_copying_reset = reset ? 1 : 0;
        copy(arg);
        ph_copying = copying_was;
        ph_copying_reset = reset_was;
    }
    cx_ph_leave(heap, !ok || reset);
    if (!ok && host_interrupt_timing && host_interrupt_timing[0])
        host_interrupt_timing[1] = cx_clock_ns();
    return (cx_bool)ok;
}

cx_bool cx_plugin_call_slots(cx_u64 heap, cx_i64 fuel, void (*run)(void*), void (*copy)(void*), void* arg,
                             const cx_i64* words, cx_bool loading) {
    return plugin_call(heap, fuel, run, copy, arg, 1, (registration_scope){words, loading});
}

cx_bool cx_plugin_call_out(cx_u64 heap, cx_i64 fuel, void (*run)(void*), void (*copy)(void*), void* arg, cx_bool reset) {
    return plugin_call(heap, fuel, run, copy, arg, reset, (registration_scope){0});
}

cx_bool cx_plugin_call(cx_u64 heap, cx_i64 fuel, void (*run)(void*), void* arg) {
    return cx_plugin_call_out(heap, fuel, run, NULL, arg, 0);
}

/* --- plugins bound to their host (CLX-623) -----------------------------------------------------
 * A plugin library, which `calx build --plugin` builds with `--fuel`, carries a runtime of its own,
 * so its ticks, its stack check, its allocations and its panics would be its own, out of reach of
 * the program's `std.plugin` calls: a thread-local variable can't be shared across a shared
 * library's boundary, and a Windows DLL can't import one from the program at all. So the program
 * hands the library a table of its runtime's functions, `host_table`, through the `bind` function
 * in the library's `calx_plugin_info` descriptor, before the library starts (`cx_plugin_bind` here,
 * std.plugin's `bind` in Calx; a host that isn't Calx can give a table of its own). Then each of
 * the library's `@export_c` calls (`plug_call`):
 *
 * - asks the program, with `enter`, what its thread has as the call starts: the fuel left and the
 *   budget it's from, the stack floor, whether its call is in a plugin heap, and whether a panic
 *   would come back to its `isolate` or plugin's call. The library's own `cx_fuel` and
 *   `cx_stack_floor` take those values for the call, so its ticks cost what they always do, and it
 *   gives what it spent back with `spend` as it returns, or before its panic goes on;
 * - inside the program's plugin heap, sets its own `cx_ph_cur` to CX_PH_HOST, so every allocation
 *   it makes is the program's, in that heap (`heap_alloc`), and a block in the program's heaps is
 *   freed or grown there (`heap_free`, `heap_realloc`, calx_alloc.c), which a panic's reset frees
 *   with the rest. A heap that's full gives null rather than panicking, and the library panics in
 *   its own runtime, keeping its stack trace and context;
 * - gives the program an `abandon` callback in `enter` and keeps its saved state off the C stack
 *   (`plug_saved`), so if the program jumps past an active call (from a stack overflow in a large
 *   frame or a panic in a host callback), `lib_restore` calls each skipped call's `abandon`,
 *   innermost first, to put the library's thread state back;
 * - when the program would catch a panic, marks a CATCH_HOST point, where a panic in the library,
 *   or its fuel running out, comes back with its text. The library's state is put back there, so
 *   it goes on rather than stopping, and the text goes to the program with `take_panic`, which
 *   copies it as a panic of its own; `raise` then jumps to the program's point. Only the library's
 *   C frame for the call is between the two, which holds nothing to undo. The trace is the one
 *   the library wrote where it panicked, its Calx frames and then the program's, and the context
 *   is the library's, then the program's.
 *
 * What the library does on its own threads, and its calls from outside the program's `isolate` and
 * plugin calls, panic as a library's always do: the call returns its `on_panic` value, and the
 * library stops until it's started again. */

#define HOST_ABI 1u

typedef struct {
    cx_i64 fuel;            /* what the thread has left, CX_FUEL_NONE without a budget */
    cx_i64 fuel_given;      /* the budget it's from, or -1 for no budget (the counter never stops it) */
    cx_usize stack_floor;   /* where no function built with `--fuel` may start below, or 0 */
    cx_usize heap_lo;       /* the range every plugin heap of the program's is in */
    cx_usize heap_span;
    cx_usize heap_limit;    /* the bytes the heap holds at most */
    cx_bool heap;           /* 1 inside a plugin heap of the program's: allocate with `heap_alloc` */
    cx_bool catching;       /* 1 when `take_panic` takes a panic */
    void (*abandon)(void);  /* set by the plugin before `enter`; call if unwinding past the call */
} host_call;

typedef struct {
    const cx_u8* text;
    cx_usize len;
    cx_u32 values;
    cx_i64 value[4];
} host_frame;
_Static_assert(CTX_VALUES == 4, "host_frame.value matches CTX_VALUES");

typedef struct {
    const char* location;
    const char* message;
    const char* trace;           /* the library's Calx frames, a line each, innermost first */
    const host_frame* context;   /* the library's std.panic context, innermost first */
    cx_u32 context_count, context_more;
    cx_u32 out_of_fuel;          /* the program's budget ran out, at `<budget>` */
} host_panic;

typedef struct {
    void* const* frames;
    cx_u32 count;
    cx_i32 mode;
    cx_i32 ending;
} host_trace_segment;

typedef struct {
    cx_u32 abi_version, struct_size;
    void (*enter)(host_call* call);
    void (*spend)(cx_i64 ticks);
    void* (*heap_alloc)(cx_usize n);
    void (*heap_free)(void* p, cx_usize n);
    void* (*heap_realloc)(void* p, cx_usize old, cx_usize n, cx_usize keep);
    cx_bool (*take_panic)(const host_panic* panic);
    void (*raise)(void);
    cx_i64 (*registration)(cx_u32 op, cx_u32 index, cx_i64 value);
    void (*meter)(cx_i64* fuel);
    void (*scope)(const cx_i64* reserved_ticks, const cx_i64* budget);
    cx_bool (*take_panic_frames)(const host_panic* panic, const host_trace_segment* segments, cx_u32 segment_count);
    const cx_u32* (*interrupt)(void);
    cx_u64* (*interrupt_position)(void);
    cx_u64* (*interrupt_timing)(void);
} host_table;

/* The descriptor `calx_plugin_info` gives, as emit.cpp writes it: version 1, whose `bind` is
 * there when `struct_size` holds it. */
typedef struct {
    cx_u32 abi_version, struct_size;
    cx_bool trusted_required, fuel;
    cx_u8 reserved[6];
    const char* calx_version;
    const char* name;
    const char* version;
    cx_usize symbol_count;
    const void* symbols;
    cx_i32 (*bind)(const void* host);
} plugin_desc;

static void host_enter(host_call* c) {
    int tracked = c->abandon && !host_plug_overflow && host_plug_depth < HOST_PLUG_MAX;
    void* outer = cx_ph_cur;
    /* A callback calling a bound export directly lends it the suspended heap,
     * never program memory. An explicit nested Heap.run already has its own. */
    if (!outer && host_plug_depth && host_plugs[host_plug_depth - 1].heap) {
        if (!tracked) cx_panic_text("<plugin>", "too many nested plugin calls in a host callback");
        cx_ph_cur = host_plugs[host_plug_depth - 1].heap;
    }
    c->fuel = cx_fuel;
    c->fuel_given = fuel_given;
    c->stack_floor = cx_stack_floor;
    cx_ph_range(&c->heap_lo, &c->heap_span, &c->heap_limit);
    c->heap = cx_ph_cur != NULL;
#ifdef CX_PLUGIN
    /* This is a plugin library itself, in its host's heap, whose range isn't the one given. */
    if (cx_ph_cur == CX_PH_HOST) c->heap = 0;
#endif
    /* The same plugin runtime (its own plug_abandon) already has this heap
     * installed, possibly under a plugin-local Heap.run. Only lend it a new
     * heap when the host started another call, not on direct reentry. */
    for (cx_u32 i = host_plug_depth; c->heap && i; i--) {
        const host_activation* prior = &host_plugs[i - 1];
        if (prior->abandon != c->abandon) continue;
        if (prior->heap == cx_ph_cur) c->heap = 0;
        break;
    }
    if (tracked) host_plugs[host_plug_depth++] = (host_activation){
        .abandon = c->abandon, .outer_heap = outer, .heap = cx_ph_cur, .initial = cx_fuel, .given = fuel_given};
    else host_plug_overflow++;
    c->catching = tracked && !panic_cap && !cx_crit_depth && catch_takes();
}

static void host_meter(cx_i64* fuel) {
    if (!host_plug_overflow && host_plug_depth) host_plugs[host_plug_depth - 1].meter = fuel;
}

static void host_scope(const cx_i64* reserved_ticks, const cx_i64* budget) {
    if (host_plug_overflow || !host_plug_depth) return;
    host_activation* a = &host_plugs[host_plug_depth - 1];
    a->reserved_ticks = reserved_ticks;
    a->budget = budget;
}

static void host_spend(cx_i64 ticks) {
    if (host_plug_overflow) host_plug_overflow--;
    else if (host_plug_depth) {
        host_activation* a = &host_plugs[--host_plug_depth];
        cx_ph_cur = a->outer_heap;
        ticks -= a->accounted;
    }
    if (ticks > 0) cx_fuel = cx_fuel > ticks ? cx_fuel - ticks : 0;
}

/* The library's panic, kept as one of this thread's own that its point will take: 0 if no point
 * would, when nothing is kept. */
static cx_bool host_take_panic_head(const host_panic* p) {
    if (panic_cap || cx_crit_depth || !catch_takes()) return 0;
    if (p->out_of_fuel) {
        /* As `cx_fuel_out` does, so the point the budget was given at takes it. */
        cx_fuel = 0;
        fuel_ran_out = 1;
    }
    lib_panic_begin(p->location ? p->location : "<plugin>");
    if (p->message) panic_text(p->message);
    lib_trace_begin();
    if (p->trace && *p->trace) panic_text(p->trace);
    ctx_list* l = &panic_cap->context;
    cx_u32 n = p->context_count < CTX_LIST ? p->context_count : CTX_LIST;
    for (cx_u32 i = 0; i < n; i++) {
        const host_frame* g = &p->context[i];
        ctx_frame* f = &l->f[i];
        f->len = (cx_u32)(g->len < CTX_TEXT ? g->len : CTX_TEXT);
        if (f->len) memcpy(f->text, g->text, f->len);
        f->values = g->values < CTX_VALUES ? g->values : CTX_VALUES;
        memcpy(f->value, g->value, sizeof f->value);
    }
    l->n = n;
    l->more = p->context_more + (p->context_count - n);
    return 1;
}

static cx_bool host_take_panic(const host_panic* p) { return host_take_panic_head(p); }

static cx_bool host_take_panic_frames(const host_panic* p, const host_trace_segment* segments, cx_u32 segment_count) {
    if (!host_take_panic_head(p)) return 0;
    if (!segments || !segment_count) return 1;
    cx_u32 n = segment_count < TRACE_SEG_LIMIT ? segment_count : TRACE_SEG_LIMIT;
    for (cx_u32 i = 0; i < n; i++) {
        if (!segments[i].frames || !segments[i].count) continue;
        cx_u32 cnt = segments[i].count < TRACE_SEG_MAX ? segments[i].count : TRACE_SEG_MAX;
        int mode = segments[i].mode;
        if (mode < 0 || mode > 3) continue;
        int ending = segments[i].ending < 0 ? 0 : segments[i].ending;
        cap_add_frames(panic_cap, segments[i].frames, cnt, mode, ending);
    }
    return 1;
}

/* Ends the panic `host_take_panic` kept, as `cx_panic_end` ends one, and jumps to the point. This
 * thread's context goes after the library's. Its frames are in the library's trace already, which
 * was written from where the panic was, through this program's frames, which the trace reader
 * reads in whichever module they are. */
static CX_COLD void host_raise(void) {
    panic_capture* c = panic_cap;
    if (!c) lib_give_up("<plugin>", "a plugin library raised a panic it hadn't given");
    int here = !par_buffered || catch_here();
    ctx_list mine;
    ctx_collect(&mine);
    for (cx_u32 i = 0; i < mine.n; i++) {
        if (c->context.n < CTX_LIST) c->context.f[c->context.n++] = mine.f[i];
        else c->context.more++;
    }
    c->context.more += mine.more;
    if (!here) par_panicked();
    lib_finish();
}

const cx_u32* cx_plugin_set_interrupt(const cx_u32* flag) {
    const cx_u32* old = cx_plugin_interrupt;
    cx_plugin_interrupt = flag;
    return old;
}

static const cx_u32* host_interrupt(void) { return cx_plugin_interrupt; }

cx_u64* cx_plugin_set_interrupt_position(cx_u64* position) {
    cx_u64* old = host_poll_position;
    host_poll_position = position;
    return old;
}

static cx_u64* host_interrupt_position(void) { return host_poll_position; }

cx_u64* cx_plugin_set_interrupt_timing(cx_u64* timing) {
    cx_u64* old = host_interrupt_timing;
    host_interrupt_timing = timing;
    return old;
}

static cx_u64* host_timing(void) { return host_interrupt_timing; }

static const host_table host_rt = {HOST_ABI,
                                   (cx_u32)sizeof(host_table),
                                   host_enter,
                                   host_spend,
                                   cx_ph_lend,
                                   cx_free,
                                   cx_ph_relend,
                                   host_take_panic,
                                   host_raise,
                                   host_registration,
                                   host_meter,
                                   host_scope,
                                   host_take_panic_frames,
                                   host_interrupt,
                                   host_interrupt_position,
                                   host_timing};

cx_i32 cx_plugin_bind(const void* descriptor) {
    const plugin_desc* d = (const plugin_desc*)descriptor;
    if (!d || d->abi_version != 1) return 1;
    if (d->struct_size < sizeof(plugin_desc) || !d->bind) return 2;
    cx_i32 r = d->bind(&host_rt);
    if (r > 0) return 0;
    return r < 0 ? 4 : 3;
}

#ifdef CX_PLUGIN
/* The program this library is bound to, or null. */
static const host_table* plug_host;

/* Saved state for each active bound call on this thread, kept off the C stack so the host can
 * restore it through `plug_abandon` if a stack overflow or callback panic jumps past `plug_call`
 * (CLX-623). */
#define PLUG_SAVED_MAX 64
typedef struct {
    lib_state state;
    lib_catch* top;
    cx_i64 fuel;
    int fuel_disarmed;
    cx_i64 fuel_saved;
    int fuel_ran_out;
    const cx_u32* interrupt;
    cx_i64 poll_at;
    cx_u64 poll_count;
    cx_u64 poll_target;
    cx_u64* poll_result;
    cx_u64* interrupt_timing;
    cx_usize host_limit;
    cx_u64 heap_owner;
    panic_capture* panic_cap;
    panic_capture* plug_forward;
    int plug_out_of_fuel;
    int in_host_heap;
    int entered_host_heap;
    cx_u64 saved_host_gen;
    cx_u64 call_host_gen;
} plug_rec;

static _Thread_local plug_rec plug_saved[PLUG_SAVED_MAX];
static _Thread_local cx_u32 plug_saved_depth;

static void plug_abandon(void) {
    if (!plug_saved_depth) return;
    plug_rec r = plug_saved[--plug_saved_depth];
    if (r.entered_host_heap) cx_panic_trace_purge_host_gen(r.call_host_gen);
    trace_host_gen = r.saved_host_gen;
    if (!r.in_host_heap) __atomic_store_n(&catch_ever, 1, __ATOMIC_RELEASE);
    if (panic_cap && panic_cap != r.panic_cap) cap_free(panic_cap);
    panic_cap = r.panic_cap;
    if (plug_forward && plug_forward != r.plug_forward) cap_free(plug_forward);
    plug_forward = r.plug_forward;
    plug_out_of_fuel = r.plug_out_of_fuel;
    fuel_ran_out = r.fuel_ran_out;
    cx_plugin_interrupt = r.interrupt;
    cx_plugin_poll_at = r.poll_at;
    cx_plugin_poll_count = r.poll_count;
    cx_plugin_poll_target = r.poll_target;
    plugin_poll_result = r.poll_result;
    plugin_interrupt_timing = r.interrupt_timing;
    lib_top = r.top;
    cx_u64 abandoned_owner = cx_ph_owner;
    cx_ph_abandon(r.state.heap);
    cx_ph_owner = r.heap_owner;
    lib_restore(&r.state);
    cx_ph_reclaim(abandoned_owner);
    cx_fuel = r.fuel;
    fuel_disarmed = r.fuel_disarmed;
    fuel_saved = r.fuel_saved;
    cx_host_limit = r.host_limit;
}

/* `bind` in this library's descriptor: 1 when `host`'s table is this library's host's from now on,
 * or with null, when it has none; 0 when the library is running, as calls already in it would see
 * the change halfway; -1 when the table is of a version, size or shape this library can't use. */
cx_i32 cx_plugin_take_host(const void* host) {
    const host_table* h = (const host_table*)host;
    if (h && (h->abi_version != HOST_ABI || h->struct_size < offsetof(host_table, registration) ||
              !h->enter || !h->spend)) return -1;
    while (__atomic_exchange_n(&init_lock, 1, __ATOMIC_ACQUIRE)) CX_SPIN_PAUSE();
    int ok = __atomic_load_n(&rt_state, __ATOMIC_ACQUIRE) != 1;
    if (ok) {
        __atomic_store_n(&cx_host_span, 0, __ATOMIC_RELEASE);
        __atomic_store_n(&cx_host_lo, 0, __ATOMIC_RELAXED);
        cx_host_alloc = h ? h->heap_alloc : NULL;
        cx_host_free = h ? h->heap_free : NULL;
        cx_host_realloc = h ? h->heap_realloc : NULL;
        __atomic_store_n(&plug_host, h, __ATOMIC_RELEASE);
    }
    __atomic_store_n(&init_lock, 0, __ATOMIC_RELEASE);
    return ok ? 1 : 0;
}

/* An `@export_c` call from the program this library is bound to: `run(args)` on the program
 * thread's fuel and stack floor, in its plugin heap when its call is in one, and with a panic the
 * program would catch given to it. `run_was` is the run to put back. 1 if `run` returned, and 0 if
 * it panicked and the library heard of it, as `cx_staticlib_call` gives. */
static int plug_call(const host_table* host, const char* name, void (*run)(void*), void* args, cx_u32 run_was) {
    int tracked = plug_saved_depth < PLUG_SAVED_MAX;
    host_call hc;
    memset(&hc, 0, sizeof hc);
    if (tracked) hc.abandon = plug_abandon;
    host->enter(&hc);
    plug_rec saved;
    lib_save(&saved.state);
    saved.state.run = run_was;
    saved.top = lib_top;
    saved.fuel = cx_fuel;
    saved.fuel_disarmed = fuel_disarmed;
    saved.fuel_saved = fuel_saved;
    saved.fuel_ran_out = fuel_ran_out;
    saved.interrupt = cx_plugin_interrupt;
    saved.poll_at = cx_plugin_poll_at;
    saved.poll_count = cx_plugin_poll_count;
    saved.poll_target = cx_plugin_poll_target;
    saved.poll_result = plugin_poll_result;
    saved.interrupt_timing = plugin_interrupt_timing;
    cx_u64* position = host->struct_size >= offsetof(host_table, interrupt_position) + sizeof(host->interrupt_position) && host->interrupt_position
                           ? host->interrupt_position() : NULL;
    cx_plugin_poll_count = 0;
    cx_plugin_poll_target = position ? position[0] : 0;
    plugin_poll_result = position ? &position[1] : NULL;
    plugin_interrupt_timing = host->struct_size >= offsetof(host_table, interrupt_timing) + sizeof(host->interrupt_timing) && host->interrupt_timing
                                  ? host->interrupt_timing() : NULL;
    cx_plugin_interrupt = host->struct_size >= offsetof(host_table, interrupt) + sizeof(host->interrupt) && host->interrupt
                              ? host->interrupt() : NULL;
    saved.host_limit = cx_host_limit;
    saved.heap_owner = cx_ph_owner;
    cx_ph_owner = CX_PH_OWNER_PENDING;
    saved.panic_cap = panic_cap;
    saved.plug_forward = plug_forward;
    saved.plug_out_of_fuel = plug_out_of_fuel;
    cx_i64 start_fuel = hc.fuel < 0 ? 0 : hc.fuel;
    cx_fuel = start_fuel;
    poll_later();
    fuel_given = hc.fuel_given;
    fuel_reserved = 0;
    if (host->struct_size >= offsetof(host_table, scope) && host->meter) host->meter(&cx_fuel);
    if (host->struct_size >= offsetof(host_table, scope) + sizeof(host->scope) && host->scope)
        host->scope(&fuel_reserved, &fuel_given);
    if (hc.stack_floor > cx_stack_floor) cx_stack_floor = hc.stack_floor;
    saved.saved_host_gen = trace_host_gen;
    saved.entered_host_heap = 0;
    saved.call_host_gen = 0;
    int can_heap = host->heap_alloc && host->heap_free && host->heap_realloc;
    if (hc.heap && can_heap) {
        if (hc.heap_span != __atomic_load_n(&cx_host_span, __ATOMIC_RELAXED) ||
            (__UINTPTR_TYPE__)hc.heap_lo != __atomic_load_n(&cx_host_lo, __ATOMIC_RELAXED)) {
            if (hc.heap_span) {
                __atomic_store_n(&cx_host_lo, (__UINTPTR_TYPE__)hc.heap_lo, __ATOMIC_RELAXED);
                __atomic_store_n(&cx_host_span, hc.heap_span, __ATOMIC_RELEASE);
            } else {
                __atomic_store_n(&cx_host_span, 0, __ATOMIC_RELEASE);
                __atomic_store_n(&cx_host_lo, 0, __ATOMIC_RELAXED);
            }
        }
        cx_host_limit = hc.heap_limit;
        cx_ph_cur = CX_PH_HOST;
        saved.entered_host_heap = 1;
        saved.call_host_gen = __atomic_add_fetch(&trace_host_gen_seq, 1, __ATOMIC_RELAXED);
        trace_host_gen = saved.call_host_gen;
    }
    saved.in_host_heap = cx_ph_cur != NULL;
    if (tracked) plug_saved[plug_saved_depth++] = saved;
    plug_out_of_fuel = 0;
    plug_forward = 0;
    int can_catch = host->take_panic && host->raise;
    int ok = lib_run(hc.catching && can_catch ? CATCH_HOST : CATCH_LIBRARY, name, run, args);
    cx_i64 left = cx_fuel < 0 ? 0 : cx_fuel;
    cx_i64 spent = start_fuel > left ? start_fuel - left : 0;
    if (tracked) plug_saved_depth--;
    cx_fuel = saved.fuel;
    cx_plugin_interrupt = saved.interrupt;
    cx_plugin_poll_at = saved.poll_at;
    cx_plugin_poll_count = saved.poll_count;
    cx_plugin_poll_target = saved.poll_target;
    plugin_poll_result = saved.poll_result;
    plugin_interrupt_timing = saved.interrupt_timing;
    fuel_given = saved.state.fuel_given;
    fuel_reserved = saved.state.fuel_reserved;
    cx_stack_floor = saved.state.stack_floor;
    cx_ph_cur = saved.state.heap;
    trace_host_gen = saved.saved_host_gen;
    if (saved.entered_host_heap) cx_panic_trace_purge_host_gen(saved.call_host_gen);
    cx_host_limit = saved.host_limit;
    cx_ph_owner = saved.heap_owner;
    lib_my_run = run_was;
    int out_of_fuel = plug_out_of_fuel;
    plug_out_of_fuel = saved.plug_out_of_fuel;
    panic_capture* c = plug_forward;
    plug_forward = saved.plug_forward;
    host->spend(spent);
    if (!c) return ok;
    host_frame frames[CTX_LIST];
    for (cx_u32 i = 0; i < c->context.n; i++) {
        const ctx_frame* f = &c->context.f[i];
        frames[i].text = f->text;
        frames[i].len = f->len;
        frames[i].values = f->values;
        memcpy(frames[i].value, f->value, sizeof frames[i].value);
    }
    int has_raw = host->struct_size >= offsetof(host_table, take_panic_frames) + sizeof(host->take_panic_frames) &&
                  host->take_panic_frames;
    cx_bool taken = 0;
    int tried_raw = 0;
    if (has_raw && c->seg_count) {
        host_trace_segment* segs = (host_trace_segment*)malloc(c->seg_count * sizeof *segs);
        if (segs) {
            for (cx_u32 i = 0; i < c->seg_count; i++) {
                segs[i].frames = c->segs[i].frames;
                segs[i].count = c->segs[i].count;
                segs[i].mode = c->segs[i].mode;
                segs[i].ending = c->segs[i].ending;
            }
            host_panic p = {c->at, c->message, c->trace, frames, c->context.n, c->context.more, (cx_u32)out_of_fuel};
            taken = host->take_panic_frames(&p, segs, c->seg_count);
            free(segs);
            tried_raw = 1;
        }
    }
    if (!tried_raw) {
        cap_symbolize(c);
        host_panic p = {c->at, c->message, c->trace, frames, c->context.n, c->context.more, (cx_u32)out_of_fuel};
        taken = host->take_panic(&p);
    }
    if (taken) {
        cap_free(c);
        host->raise();
        return 0;
    }
    /* The program didn't take it after all, so the library hears of it, as it would unbound. */
    lib_deliver(c, name, 0);
    cap_free(c);
    return 0;
}
#endif

cx_i64 cx_registration(cx_u32 op, cx_u32 index, cx_i64 value) {
#ifdef CX_PLUGIN
    const host_table* h = __atomic_load_n(&plug_host, __ATOMIC_ACQUIRE);
    if (!h || h->struct_size < offsetof(host_table, meter) || !h->registration) return 0;
    return h->registration(op, index, value);
#else
    return host_registration(op, index, value);
#endif
}

/* Declared by std/panic.calx: the panic `isolate` last caught on this thread, by `part`, as the
 * hook's is (`cx_panic_got`): 0 its message, 1 where it was, 2 its trace, 3 the thread's name. Its
 * context is `src` 2 of `cx_panic_context_count` and the rest. */
const cx_u8* cx_panic_caught(cx_u32 part) {
    panic_capture* c = catch_caught;
    if (!c) return (const cx_u8*)"";
    switch (part) {
    case 0: return (const cx_u8*)c->message;
    case 1: return (const cx_u8*)c->at;
    case 2: return (const cx_u8*)c->trace;
    default: return (const cx_u8*)c->thread;
    }
}

cx_usize cx_panic_caught_len(cx_u32 part) { return strlen((const char*)cx_panic_caught(part)); }

struct trace_raw {
    cx_u32 refs;
    cx_u32 state; /* 0 = raw, 1 = symbolizing, 2 = ready */
    void* heap;   /* cx_ph_cur when allocated, or NULL */
    cx_u64 host_gen; /* per-activation token when heap == CX_PH_HOST, else 0 */
    cx_u32 seg_count;
    cx_usize alloc_size;
    cx_String text;
    cx_u8* text_buf;
    trace_raw* prev;
    trace_raw* next;
    int linked;
    trace_seg segs[];
};

#ifdef _WIN32
static SRWLOCK trace_raw_mutex = SRWLOCK_INIT;
static void trace_raw_lock(void) { AcquireSRWLockExclusive(&trace_raw_mutex); }
static void trace_raw_unlock(void) { ReleaseSRWLockExclusive(&trace_raw_mutex); }
#else
static pthread_mutex_t trace_raw_mutex = PTHREAD_MUTEX_INITIALIZER;
static void trace_raw_lock(void) { pthread_mutex_lock(&trace_raw_mutex); }
static void trace_raw_unlock(void) { pthread_mutex_unlock(&trace_raw_mutex); }
#endif

static trace_raw* trace_raw_head;
static cx_usize trace_raw_live;

static void trace_raw_link(trace_raw* r) {
    trace_raw_lock();
    r->prev = NULL;
    r->next = trace_raw_head;
    if (trace_raw_head) trace_raw_head->prev = r;
    trace_raw_head = r;
    r->linked = 1;
    __atomic_fetch_add(&trace_raw_live, 1, __ATOMIC_RELEASE);
    trace_raw_unlock();
}

static void trace_raw_unlink_locked(trace_raw* r) {
    if (!r->linked) return;
    if (r->prev) r->prev->next = r->next;
    else trace_raw_head = r->next;
    if (r->next) r->next->prev = r->prev;
    r->prev = r->next = NULL;
    r->linked = 0;
    __atomic_fetch_sub(&trace_raw_live, 1, __ATOMIC_RELEASE);
}

static void trace_raw_unwind_to(sym_frame* target) {
    while (sym_top && sym_top != target) {
        sym_frame* f = sym_top;
        sym_top = f->prev;
        sym_out.buf = f->prev_out_buf;
        sym_out.cap = f->prev_out_cap;
        sym_out.len = f->prev_out_len;
        if (f->buf) free(f->buf);
        __atomic_store_n(&f->raw->state, 0, __ATOMIC_RELEASE);
    }
}

static trace_raw* trace_raw_alloc(const trace_seg* segs, cx_u32 seg_count) {
    if (!seg_count) return 0;
    cx_usize total_frames = 0;
    for (cx_u32 i = 0; i < seg_count; i++) total_frames += segs[i].count;
    if (!total_frames) return 0;
    cx_usize bytes = sizeof(trace_raw) + seg_count * sizeof(trace_seg) + total_frames * sizeof(void*);
    trace_raw* r = (trace_raw*)cx_alloc(bytes);
    r->refs = 1;
    r->state = 0;
    r->heap = cx_ph_cur;
#ifdef CX_PLUGIN
    r->host_gen = cx_ph_cur == CX_PH_HOST ? trace_host_gen : 0;
#else
    r->host_gen = 0;
#endif
    r->seg_count = seg_count;
    r->alloc_size = bytes;
    r->text = (cx_String){0};
    r->text_buf = 0;
    r->prev = r->next = NULL;
    r->linked = 0;
    void** dst = (void**)(r->segs + seg_count);
    for (cx_u32 i = 0; i < seg_count; i++) {
        r->segs[i].frames = dst;
        r->segs[i].count = segs[i].count;
        r->segs[i].mode = segs[i].mode;
        r->segs[i].ending = segs[i].ending;
        if (segs[i].count) {
            memcpy(dst, segs[i].frames, segs[i].count * sizeof(void*));
            dst += segs[i].count;
        }
    }
    trace_raw_link(r);
    return r;
}

static trace_raw* trace_raw_alloc_ready(const cx_String* text) {
    trace_raw* r = (trace_raw*)cx_alloc(sizeof(trace_raw));
    r->refs = 1;
    r->state = 2;
    r->heap = cx_ph_cur;
#ifdef CX_PLUGIN
    r->host_gen = cx_ph_cur == CX_PH_HOST ? trace_host_gen : 0;
#else
    r->host_gen = 0;
#endif
    r->seg_count = 0;
    r->alloc_size = sizeof(trace_raw);
    r->text = (cx_String){0};
    r->text_buf = 0;
    r->prev = r->next = NULL;
    r->linked = 0;
    if (text->len > 0) {
        cx_u8* out = (cx_u8*)malloc(text->len);
        if (out) {
            memcpy(out, text->ptr, text->len);
            r->text_buf = out;
            r->text.ptr = out;
            r->text.len = text->len;
            r->text.cap = CX_VIEW_CAP;
        }
    }
    trace_raw_link(r);
    return r;
}

static void trace_raw_materialize(trace_raw* r) {
    if (__atomic_load_n(&r->state, __ATOMIC_ACQUIRE) == 2) return;
    for (sym_frame* f = sym_top; f; f = f->prev) {
        if (f->raw == r) return;
    }
    for (;;) {
        cx_u32 expected = 0;
        if (__atomic_compare_exchange_n(&r->state, &expected, 1, 0, __ATOMIC_ACQ_REL, __ATOMIC_ACQUIRE)) {
            char* buf = (char*)malloc(CAP_TRACE);
            size_t len = 0;
            if (buf) {
                buf[0] = 0;
                sym_frame frame = {sym_top, r, buf, sym_out.buf, sym_out.cap, sym_out.len};
                sym_top = &frame;
                sym_out.buf = buf;
                sym_out.cap = CAP_TRACE;
                sym_out.len = &len;
                for (cx_u32 i = 0; i < r->seg_count; i++) {
                    cx_trace_write_frames(sym_emit, r->segs[i].frames, (int)r->segs[i].count, r->segs[i].mode,
                                          r->segs[i].ending);
                }
                sym_out.buf = frame.prev_out_buf;
                sym_out.cap = frame.prev_out_cap;
                sym_out.len = frame.prev_out_len;
                sym_top = frame.prev;
                catch_utf8(buf, len);
                if (len > 0) {
                    cx_u8* out = (cx_u8*)malloc(len);
                    if (out) {
                        memcpy(out, buf, len);
                        r->text_buf = out;
                        r->text.ptr = out;
                        r->text.len = len;
                        r->text.cap = CX_VIEW_CAP;
                    }
                }
                free(buf);
            }
            __atomic_store_n(&r->state, 2, __ATOMIC_RELEASE);
            return;
        }
        if (expected == 2) return;
        CX_SPIN_PAUSE();
    }
}

void cx_panic_trace_before_unload(void* handle) {
    if (!handle || !__atomic_load_n(&trace_raw_live, __ATOMIC_ACQUIRE)) return;
    trace_raw_lock();
    for (trace_raw* r = trace_raw_head; r; r = r->next) {
        if (__atomic_load_n(&r->state, __ATOMIC_ACQUIRE) == 2) continue;
        int hit = 0;
        for (cx_u32 i = 0; i < r->seg_count && !hit; i++) {
            if (cx_trace_module_has_frames(handle, r->segs[i].frames, (int)r->segs[i].count)) hit = 1;
        }
        if (hit) trace_raw_materialize(r);
    }
    trace_raw_unlock();
}

void cx_panic_trace_purge_heap(void* heap) {
    if (!heap || !__atomic_load_n(&trace_raw_live, __ATOMIC_ACQUIRE)) return;
    trace_raw_lock();
    trace_raw* r = trace_raw_head;
    while (r) {
        trace_raw* next = r->next;
        if (r->heap == heap) {
            trace_raw_unlink_locked(r);
            if (r->text_buf) {
                free(r->text_buf);
                r->text_buf = 0;
            }
        }
        r = next;
    }
    trace_raw_unlock();
}

#ifdef CX_PLUGIN
static void cx_panic_trace_purge_host_gen(cx_u64 gen) {
    if (!gen || !__atomic_load_n(&trace_raw_live, __ATOMIC_ACQUIRE)) return;
    trace_raw_lock();
    trace_raw* r = trace_raw_head;
    while (r) {
        trace_raw* next = r->next;
        if (r->heap == CX_PH_HOST && r->host_gen == gen) {
            trace_raw_unlink_locked(r);
            if (r->text_buf) {
                free(r->text_buf);
                r->text_buf = 0;
                r->text = (cx_String){0};
                __atomic_store_n(&r->state, 0, __ATOMIC_RELEASE);
            }
        }
        r = next;
    }
    trace_raw_unlock();
}
#endif

cx_u64 cx_panic_caught_trace(void) {
    panic_capture* c = catch_caught;
    if (!c || !c->seg_count) return 0;
    trace_raw* r = trace_raw_alloc(c->segs, c->seg_count);
    cap_clear_segs(c);
    return (cx_u64)(uintptr_t)r;
}

const cx_String* cx_panic_trace_read(const cx_String* trace, cx_u64 raw) {
    if (!raw) return trace;
    trace_raw* r = (trace_raw*)(uintptr_t)raw;
    trace_raw_materialize(r);
    return &r->text;
}

cx_String* cx_panic_trace_mut(cx_String* trace, cx_u64* raw) {
    if (!*raw) return trace;
    trace_raw* r = (trace_raw*)(uintptr_t)*raw;
    trace_raw_materialize(r);
    cx_String owned = cx_string_from((cx_str){r->text.ptr, r->text.len});
    cx_drop_String(trace);
    *trace = owned;
    cx_panic_trace_release(*raw);
    *raw = 0;
    return trace;
}

cx_u64 cx_panic_trace_retain(cx_u64 raw) {
    if (!raw) return 0;
    trace_raw* r = (trace_raw*)(uintptr_t)raw;
    int cross_heap = r->heap != cx_ph_cur;
#ifdef CX_PLUGIN
    if (!cross_heap && cx_ph_cur == CX_PH_HOST && r->host_gen != trace_host_gen) cross_heap = 1;
#endif
    if (cross_heap) {
        if (__atomic_load_n(&r->state, __ATOMIC_ACQUIRE) == 2) {
            return (cx_u64)(uintptr_t)trace_raw_alloc_ready(&r->text);
        }
        return (cx_u64)(uintptr_t)trace_raw_alloc(r->segs, r->seg_count);
    }
    __atomic_fetch_add(&r->refs, 1, __ATOMIC_RELAXED);
    return raw;
}

void cx_panic_trace_release(cx_u64 raw) {
    if (!raw) return;
    trace_raw* r = (trace_raw*)(uintptr_t)raw;
    cx_u32 prev = __atomic_load_n(&r->refs, __ATOMIC_RELAXED);
    for (;;) {
        if (prev == 1) {
            trace_raw_lock();
            if (__atomic_compare_exchange_n(&r->refs, &prev, 0, 0, __ATOMIC_ACQ_REL, __ATOMIC_RELAXED)) {
                trace_raw_unlink_locked(r);
                trace_raw_unlock();
                if (r->text_buf) free(r->text_buf);
                cx_free(r, r->alloc_size);
                return;
            }
            trace_raw_unlock();
            continue;
        }
        if (__atomic_compare_exchange_n(&r->refs, &prev, prev - 1, 0, __ATOMIC_ACQ_REL, __ATOMIC_RELAXED)) {
            return;
        }
    }
}

void cx_panic_caught_done(void) {
    cap_free(catch_caught);
    catch_caught = 0;
}

static const ctx_list* catch_context(void) { return catch_caught ? &catch_caught->context : 0; }

#ifdef CX_STATICLIB
int cx_staticlib_call(const char* name, void (*run)(void*), void* args) {
    int state = __atomic_load_n(&rt_state, __ATOMIC_ACQUIRE);
    if (__builtin_expect(state != 1, 0)) {
        /* Stopped by a panic: refused, quietly, as the host knows why. */
        if (state == 3) return 0;
        refuse_call(name, state);
    }
    cx_u32 was = lib_my_run;
    lib_my_run = __atomic_load_n(&lib_runs, __ATOMIC_ACQUIRE);
#ifdef CX_PLUGIN
    const host_table* host = __atomic_load_n(&plug_host, __ATOMIC_ACQUIRE);
    if (host) return plug_call(host, name, run, args, was);
#endif
    int ok = lib_run(CATCH_LIBRARY, name, run, args);
    lib_my_run = was;
    return ok;
}

/* For calx_thread.c: the run a thread being started works for, and a thread of the library's,
 * started on `run(task)` for run `run_of`, with a place to come back to if it panics. */
cx_u32 cx_staticlib_run_now(void) { return lib_my_run ? lib_my_run : __atomic_load_n(&lib_runs, __ATOMIC_ACQUIRE); }

void cx_staticlib_thread(void (*run)(void*), void* task, cx_u32 run_of) {
    lib_my_run = run_of;
    (void)lib_run(CATCH_LIBRARY, NULL, run, task);
    lib_my_run = 0;
}

/* For calx_thread.c: whether a thread waiting on a queue should stop waiting. */
int cx_staticlib_told(void) {
    cx_u32 run = lib_my_run ? lib_my_run : __atomic_load_n(&lib_runs, __ATOMIC_ACQUIRE);
    return run <= __atomic_load_n(&lib_stopped, __ATOMIC_SEQ_CST);
}
#endif

/* After a panic in `p`'s top job, whose open word was `w`, on its owner, once the chunks before
 * the first one that panicked, `first`, have run and their output is written: waits for every
 * worker to leave the job, so the pool is ready for the next loop, then gives the panic, with the
 * frames outside the loop, to the point outside it. */
static CX_COLD void lib_par_end(par_pool* p, cx_u32 w, cx_u64 first) {
    par_nudge(p);
    par_notify(p, 0, p->started, w + 1, 0, 0);
    int sparse = __atomic_load_n(&p->offer, __ATOMIC_RELAXED) >> 32 == w;
    for (unsigned spins = 0; par_scan(p, w, p->started, sparse, 1, 1); spins++) {
        if (spins < 4096) par_pause();
        else par_yield();
    }
    /* What chunks after the first that panicked printed, which isn't written. */
    for (cx_u64 c = first + 1; c < p->top.chunks; c++) {
        par_out* o = p->top.outs[c];
        if (!o) continue;
        free(o->p);
        free(o);
        p->top.outs[c] = 0;
    }
    cap_par_take(&p->top);
    if (panic_cap && panic_cap->quiet) cap_capture_trace(panic_cap, 2, 0);
    else cx_trace_write(panic_text, 2, 0);
    lib_finish();
}

/* A thread's turn helping the inner job `j`, as `par_help_once` takes it. */
static void lib_help_turn(void* j) { (void)par_claim((par_job*)j, 0, 0); }

#ifdef CX_STATICLIB
/* The host's: its hook, which may be null, for every panic from now on. */
CX_EXPORT_C void calx_on_panic(void (*hook)(void* ctx, const calx_panic* panic), void* ctx) {
    lib_lock_take();
    lib_hook = hook;
    lib_hook_ctx = ctx;
    lib_lock_give();
}

/* The host's: the panic that stopped the library, or null, until the next `calx_init`. */
CX_EXPORT_C const calx_panic* calx_panicked(void) { return __atomic_load_n(&lib_has_first, __ATOMIC_ACQUIRE) ? &lib_first : NULL; }
#endif

/* Declared by std/pool.calx. */
cx_usize cx_workers(void) { return par_threads(); }

/* Declared by std/pool.calx, which checks that `n` isn't 0. */
void cx_set_workers(cx_usize n) {
    if (par_depth) {
        cx_panic_begin("std.pool.set_workers");
        panic_text("can't change the number of workers inside a `parallel for`");
        cx_panic_end();
    }
    if (par_service) {
        cx_panic_begin("std.pool.set_workers");
        panic_text("can't change the number of workers on a thread `Thread.spawn` started, whose loops run on it alone");
        cx_panic_end();
    }
    par_main.target = n;
}

static void* par_aligned(size_t size) {
#ifdef _WIN32
    void* q = _aligned_malloc(size, 128);
#else
    void* q = aligned_alloc(128, size);
#endif
    if (!q) par_fail("panic at <memory>: out of memory\n");
    return q;
}

static void par_aligned_free(void* q) {
#ifdef _WIN32
    _aligned_free(q);
#else
    free(q);
#endif
}

static void par_start_workers(par_pool* p, cx_usize threads) {
    while (p->started + 1 < threads) {
        if (p->started == p->lines_cap) {
            cx_usize cap = p->lines_cap ? p->lines_cap * 2 : 16;
            par_line** lines = realloc(p->lines, cap * sizeof *lines);
            if (!lines) par_fail("panic at <memory>: out of memory\n");
            p->lines = lines;
            p->lines_cap = cap;
        }
        par_line* line = par_aligned(sizeof(par_line));
        memset(line, 0, sizeof *line);
        p->lines[p->started] = line;
        line->active = &p->lines[p->started - p->started % 32]->group_active;
        line->bit = (cx_u32)1 << (p->started % 32);
#ifdef __linux__
        line->epoch = &p->lines[p->started - p->started % 32]->group_epoch;
#endif
        par_start* s = malloc(sizeof *s);
        if (!s) par_fail("panic at <memory>: out of memory\n");
        s->p = p;
        s->id = p->started;
        s->line = line;
        __atomic_fetch_add(&p->alive, 1, __ATOMIC_SEQ_CST);
#ifdef _WIN32
        HANDLE h;
        if (cx_os_thread(&h, par_thread, s)) par_fail("panic at <parallel>: can't start a worker thread\n");
        CloseHandle(h);
#else
        pthread_t t;
        if (cx_os_thread(&t, par_thread, s)) par_fail("panic at <parallel>: can't start a worker thread\n");
        pthread_detach(t);
#endif
        p->started++;
    }
}

/* Sets up `j` of `p` for iterations `base` to `base + n` of `body`, as its owner, on `threads`
 * threads: with its chunks split evenly between their ranges if `spread`, or all in its owner's.
 * A loop's iterations can cost very different amounts, as a row through the middle of the
 * Mandelbrot set does, and the thread that has the last chunk works on while the rest wait, so
 * there are `PAR_CHUNKS` a thread, as long as each, for a loop whose time an iteration `cost` is
 * known, takes `PAR_CHUNK_US` (CLX-296). */
static void par_setup(par_pool* p, par_job* j, cx_u64 base, cx_u64 n, par_body body, void* ctx, cx_usize threads, int spread, cx_u64 cost) {
    cx_u64 chunk = n / ((cx_u64)threads * PAR_CHUNKS);
    if (cost) {
        cx_u64 least = ((cx_u64)par_tick_hz / 1000000u * PAR_CHUNK_US << 20) / cost;
        if (chunk < least) chunk = least;
    }
    if (chunk == 0) chunk = 1;
    cx_u64 chunks = n / chunk + (n % chunk != 0);
    if (spread && chunks < threads) threads = (cx_usize)chunks;
    par_size(j, chunks);
    if (threads > j->ranges_cap) {
        if (j->ranges) par_aligned_free(j->ranges);
        j->ranges = par_aligned(threads * sizeof(par_range));
        j->ranges_cap = (cx_u32)threads;
    }
    j->slots = (cx_u32)threads;
    for (cx_u32 t = 0; t < j->slots; t++) {
        cx_u64 w = 0;
        /* Round up so the owner gets a chunk to measure. */
        if (spread) w = PAR_RANGE((chunks * t + threads - 1) / threads, (chunks * (t + 1) + threads - 1) / threads);
        else if (t == par_slot) w = PAR_JOINED | PAR_RANGE(0, chunks);
        __atomic_store_n(&j->ranges[t].word, w, __ATOMIC_RELAXED);
    }
    j->pool = p;
    j->body = body;
    j->ctx = ctx;
    j->base = base;
    j->n = n;
    j->chunk = chunk;
    j->chunks = chunks;
    j->panic = PAR_NONE;
    j->caught = catch_job();
    j->cap_chunk = PAR_NONE;
    j->ctx_owner = &my_ctx;
    j->ctx_depth = my_ctx.depth;
}

/* Iterations `base` to `base + n` of a loop inside a chunk of `p`, on a slot of its own that idle
 * threads help with. Returns 0 if every slot is taken. Never inlined, so a stack trace finds
 * where the loop starts. */
static __attribute__((noinline)) int par_inner(par_pool* p, cx_u64 base, cx_u64 n, par_body body, void* ctx, cx_usize threads, cx_u64 cost, par_meter* m) {
    cx_u64 taken = __atomic_load_n(&p->taken, __ATOMIC_RELAXED);
    unsigned k;
    do {
        if (!~taken) return 0;
        k = (unsigned)__builtin_ctzll(~taken);
    } while (!__atomic_compare_exchange_n(&p->taken, &taken, taken | ((cx_u64)1 << k), 1, __ATOMIC_ACQUIRE, __ATOMIC_RELAXED));
    par_job* j = &p->nest[k];
    par_setup(p, j, base, n, body, ctx, threads, 0, cost);
    j->slot = k;
    j->up = par_cur;
    j->up_chunk = par_chunk;
    j->up_owner = par_owner;
    __atomic_store_n(&j->word, j->word + 1, __ATOMIC_SEQ_CST);
    __atomic_fetch_or(&p->open, (cx_u64)1 << k, __ATOMIC_RELEASE);
    __atomic_fetch_add(&p->opened, 1, __ATOMIC_RELAXED);
    /* A top job only calls workers for its own chunks. The first inner job also calls
     * the remaining workers, even if this loop site has never opened one before. */
    if (threads > p->top.slots && !__atomic_exchange_n(&p->invited, 1, __ATOMIC_SEQ_CST)) {
        cx_u32 top = __atomic_load_n(&p->top.word, __ATOMIC_SEQ_CST);
        if (top & 1) par_notify(p, 0, threads - 1, top + 1, 0, 0);
    }
    par_nudge(p);

    par_claim(j, 1, m);
    if (__atomic_load_n(&j->panic, __ATOMIC_ACQUIRE) != PAR_NONE) par_end_inner(j);
    par_close(j);
    __atomic_fetch_and(&p->open, ~((cx_u64)1 << k), __ATOMIC_RELEASE);
    par_drain(j);
    /* A helper's chunk may have panicked after the owner's last check. */
    if (__atomic_load_n(&j->panic, __ATOMIC_ACQUIRE) != PAR_NONE) par_end_inner(j);
    par_replay(j, j->chunks);
    __atomic_fetch_and(&p->taken, ~((cx_u64)1 << k), __ATOMIC_RELEASE);
    return 1;
}

/* Runs iterations of `body` from 0 on this thread, in batches that double, while what's left
 * looks like less than `PAR_ALONE_US` of work at the rate so far. Returns where it stopped, `n`
 * once it has run them all, and keeps the rate. */
static cx_u64 par_alone(par_site* site, cx_u64 n, par_body body, void* ctx) {
    cx_u64 start = par_ticks(), done = 0, ticks;
    par_depth++;
    for (cx_u64 batch = 1;;) {
        cx_u64 end = n - done < batch ? n : done + batch;
        if (batch < ((cx_u64)1 << 62)) batch *= 2;
        body(ctx, done, end);
        done = end;
        ticks = par_ticks() - start;
        if (done == n) break;
        /* What's left at the rate so far, ticks * (n - done) / done, once the clock has counted
         * enough to tell. */
        if (ticks < 2) continue;
        cx_u64 left, limit;
        if (__builtin_mul_overflow(ticks, n - done, &left)) break;
        if (__builtin_mul_overflow(par_tick_hz / 1000000u * PAR_ALONE_US, done, &limit) == 0 && left > limit) break;
    }
    par_depth--;
    par_learn(site, body, ticks, done);
    return done;
}

/* Iterations `base` to `n` of `body` as `p`'s top job, on `threads` threads. */
static void par_top(par_pool* p, cx_usize threads, cx_u64 base, cx_u64 n, par_body body, void* ctx, par_site* site) {
    par_meter m = {0, 0};
    par_start_workers(p, threads);
    par_job* j = &p->top;
    par_slot = 0;
    par_top_slot = 0;
    par_setup(p, j, base, n - base, body, ctx, threads, 1, site ? par_cost(site, body) : 0);
    j->up = 0;
    /* After this loop, its workers spin waiting for the next one only if this one came soon after
     * the last, and while it runs, those out of chunks wait as long for inner jobs only if its
     * chunks opened some the last time it ran (CLX-658). Only store when changed so steady-state
     * back-to-back loops keep `spin` and `nested` shared in every worker's cache. */
    cx_u32 want_spin = p->closed_at && cx_clock_ns() - p->closed_at <= PAR_SPIN_NS ? PAR_SPIN_NS : PAR_SPIN_BRIEF_NS;
    if (__atomic_load_n(&p->spin, __ATOMIC_RELAXED) != want_spin) {
        __atomic_store_n(&p->spin, want_spin, __ATOMIC_RELAXED);
    }
    cx_u32 want_nested = (cx_u32)(site && __atomic_load_n(&site->nested, __ATOMIC_RELAXED) == body);
    if (__atomic_load_n(&p->nested, __ATOMIC_RELAXED) != want_nested) {
        __atomic_store_n(&p->nested, want_nested, __ATOMIC_RELAXED);
    }
    cx_u32 opened = __atomic_load_n(&p->opened, __ATOMIC_RELAXED);
    __atomic_store_n(&p->invited, 0, __ATOMIC_RELAXED);
    cx_u32 w = j->word + 1;
    __atomic_store_n(&j->word, w, __ATOMIC_SEQ_CST);
    cx_usize workers = threads - 1, slots = j->slots - 1;
    int sparse = slots && slots < workers;
    if (sparse) {
        __atomic_store_n(&p->offer_width, workers, __ATOMIC_RELAXED);
        __atomic_store_n(&p->offer, ((cx_u64)w << 32) | slots, __ATOMIC_SEQ_CST);
        cx_usize awake = 0;
        for (cx_usize k = 0; k < workers && awake < slots; k++) {
            if (!__atomic_load_n(&p->lines[k]->parked, __ATOMIC_SEQ_CST)) awake++;
        }
        if (awake < slots) {
            cx_usize unclaimed = (cx_u32)__atomic_load_n(&p->offer, __ATOMIC_SEQ_CST);
            cx_usize wake = slots - awake;
            if (wake > unclaimed) wake = unclaimed;
            if (wake) par_notify(p, 0, workers, w, 0, wake);
        }
    } else {
        workers = slots;
        par_notify(p, 0, slots, w, 0, 0);
    }

    int depth = par_depth;
    par_depth = depth + 1;
    cx_u64 ran = par_claim(j, 1, &m);
    /* Helps the chunks still running with their inner loops, until the workers that came have
     * run every chunk. */
    for (unsigned spins = 0;; spins++) {
        if (__atomic_load_n(&j->panic, __ATOMIC_ACQUIRE) != PAR_NONE) par_end_panic(p);
        cx_u64 all = ran + par_scan(p, w, workers, sparse, 0, 0);
        if (all == j->chunks) break;
        if (par_help_once(p, w)) spins = 0;
        else if (spins < 4096) par_pause();
        else par_yield();
    }
    par_close(j);
    int opens = __atomic_load_n(&p->opened, __ATOMIC_RELAXED) != opened;
    if (want_nested || opens) par_nudge(p);
    p->closed_at = cx_clock_ns();
    if (site) {
        par_body had = __atomic_load_n(&site->nested, __ATOMIC_RELAXED);
        if (opens ? had != body : had == body) __atomic_store_n(&site->nested, opens ? body : 0, __ATOMIC_RELAXED);
    }
    /* Waits for each worker still taking chunks to let go of the job, as the next loop sets its
     * ranges up again. One past its chunks only helps inner jobs, which have all ended, until it
     * sees the job close, so it isn't waited for: on a machine where other programs want a
     * processor, the system had often preempted one there, and the loop's end waited for it to
     * run again (CLX-267). */
    for (unsigned spins = 0; par_scan(p, w, workers, sparse, 1, 0); spins++) {
        if (__atomic_load_n(&j->panic, __ATOMIC_ACQUIRE) != PAR_NONE) par_end_panic(p);
        if (spins < 4096) par_pause();
        else par_yield();
    }
    par_depth = depth;
    if (__atomic_load_n(&j->panic, __ATOMIC_ACQUIRE) != PAR_NONE) par_end_panic(p);
    par_replay(j, j->chunks);
    par_learn(site, body, m.ticks, m.iters);
}

/* `n` iterations of `body` on `p`, on `threads` threads: a loop of its own, or one inside a chunk
 * of `p`'s, or on this thread when it has one thread, one iteration, or every inner slot taken,
 * or looks like little work. */
static void par_run(par_pool* p, cx_usize threads, cx_u64 n, par_body body, void* ctx) {
    cx_u64 base = 0;
    par_site* site = 0;
    /* A loop inside one this thread runs alone, outside a chunk, runs on the same pool. */
    par_pool* home = par_home;
    if (!par_cur) par_home = p;
    if (threads > 1 && n > 1) {
        site = par_site_of(body);
        if (par_cheap(par_cost(site, body))) base = par_alone(site, n, body, ctx);
    }
    par_meter m = {0, 0};
    if (base == n) {
    } else if (threads <= 1 || n == 1 || (par_cur && !par_inner(p, base, n - base, body, ctx, threads, site ? par_cost(site, body) : 0, &m))) {
        par_depth++;
        body(ctx, base, n);
        par_depth--;
    } else if (par_cur) {
        par_learn(site, body, m.ticks, m.iters);
    } else {
        par_top(p, threads, base, n, body, ctx, site);
    }
    par_home = home;
}

/* Never inlined, and it calls on rather than jumping, so its frame stays on the stack and a stack
 * trace finds where a loop starts. A loop inside a chunk runs on the chunk's pool, and one inside
 * a loop this thread runs alone on that loop's. */
/* Inside a plugin's call, every iteration runs on the call's thread, so each allocation is from its
 * heap and is counted against its fuel, and no other thread holds a block its heap's reset frees
 * (CLX-74). The result is the same, as it is on one thread (D21). */
static void par_in_plugin(cx_u64 n, par_body body, void* ctx) {
    par_depth++;
    body(ctx, 0, n);
    par_depth--;
}

__attribute__((noinline, disable_tail_calls)) void cx_parallel(cx_u64 n, void (*body)(void* ctx, cx_u64 begin, cx_u64 end), void* ctx) {
    if (n == 0) return;
    if (__builtin_expect(cx_in_plugin(), 0)) {
        par_in_plugin(n, body, ctx);
        return;
    }
    par_pool* p = par_cur ? par_cur->pool : par_home ? par_home : &par_main;
    /* The main pool is the main thread's, so a thread `Thread.spawn` started runs its loops alone,
     * unless it runs one on a pool of the program's. */
    cx_usize threads = p != &par_main ? p->target : par_service ? 1 : par_threads();
    par_run(p, threads, n, body, ctx);
}

/* Waits until no other thread runs a loop on `p`, and takes it. */
static void par_take(par_pool* p) {
    for (unsigned spins = 0;; spins++) {
        cx_u32 was = 0;
        if (__atomic_compare_exchange_n(&p->busy, &was, 1, 0, __ATOMIC_ACQUIRE, __ATOMIC_RELAXED)) return;
        if (spins < 4096) {
            par_pause();
            continue;
        }
        __atomic_fetch_add(&p->busy_sleepers, 1, __ATOMIC_SEQ_CST);
        if (__atomic_load_n(&p->busy, __ATOMIC_SEQ_CST)) par_sleep(&p->busy, 1);
        __atomic_fetch_sub(&p->busy_sleepers, 1, __ATOMIC_RELAXED);
    }
}

static void par_give(par_pool* p) {
    __atomic_store_n(&p->busy, 0, __ATOMIC_SEQ_CST);
    if (__atomic_load_n(&p->busy_sleepers, __ATOMIC_SEQ_CST)) par_wake(&p->busy);
}

/* `parallel(pool) for` (CLX-71): the loop on the program's pool `pool`, a `par_pool*` as a number
 * in std.pool's `Pool`. Inside a chunk it runs as any loop there does, on the chunk's pool, so
 * its output and its panics go where the chunk's do, and inside a loop this thread runs alone it
 * runs on that loop's pool. Never inlined, and it calls on rather than jumping, so a stack trace
 * finds where the loop starts. */
__attribute__((noinline, disable_tail_calls)) void cx_parallel_on(cx_u64 pool, cx_u64 n, void (*body)(void* ctx, cx_u64 begin, cx_u64 end), void* ctx) {
    if (n == 0) return;
    if (par_cur || par_home || cx_in_plugin()) {
        cx_parallel(n, body, ctx);
        return;
    }
    par_pool* p = (par_pool*)(uintptr_t)pool;
    par_take(p);
    par_taken = p;
    par_run(p, p->target, n, body, ctx);
    par_taken = 0;
    par_give(p);
}

/* A pool's memory, aligned for its shared counters. */
static par_pool* par_pool_alloc(void) {
    par_pool* p = par_aligned(sizeof(par_pool));
    memset(p, 0, sizeof *p);
    return p;
}

/* Declared by std/pool.calx, which checks that `threads` isn't 0: a pool whose loops run on
 * `threads` threads, counting the one that runs the loop. Its workers start with its first loop. */
cx_u64 cx_pool_new(cx_usize threads) {
    par_pool* p = par_pool_alloc();
    p->top.panic = PAR_NONE;
    p->target = threads;
    return (cx_u64)(uintptr_t)p;
}

/* Declared by std/pool.calx: once no loop runs on the pool, stops its workers, waits for them to
 * stop, and frees it. */
void cx_pool_close(cx_u64 pool) {
    par_pool* p = (par_pool*)(uintptr_t)pool;
    par_take(p);
    __atomic_store_n(&p->stop, 1, __ATOMIC_SEQ_CST);
    par_notify(p, 0, p->started, 0, 1, 0);
    for (unsigned spins = 0; __atomic_load_n(&p->alive, __ATOMIC_SEQ_CST); spins++) {
        if (spins < 4096) par_pause();
        else par_yield();
    }
    free(p->top.done);
    free(p->top.outs);
    if (p->top.ranges) par_aligned_free(p->top.ranges);
    for (cx_usize k = 0; k < p->started; k++) par_aligned_free(p->lines[k]);
    free(p->lines);
    for (int k = 0; k < PAR_NESTED; k++) {
        free(p->nest[k].done);
        free(p->nest[k].outs);
        if (p->nest[k].ranges) par_aligned_free(p->nest[k].ranges);
    }
    par_aligned_free(p);
}
