/* Calx runtime parallel-for, panic catching, plugin host binding, and worker pools.
 * Split out of calx_rt.c so core runtime units compile in parallel and stay out of ThinLTO. */
#ifndef _WIN32
#define _GNU_SOURCE
#endif
#include "calx_rt_internal.h"

#include <limits.h>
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
#include <malloc.h>
#if defined(__x86_64__) || defined(_M_X64)
#include "calx_win32_min.h"
#else
#define WIN32_LEAN_AND_MEAN
#include <windows.h>
#endif
#pragma comment(lib, "synchronization.lib")
#define counter_hz cx_rt_counter_hz
#else
#include <errno.h>
#include <pthread.h>
#include <sched.h>
#include <setjmp.h>
#include <signal.h>
#include <sys/mman.h>
#include <sys/ucontext.h>
#include <unistd.h>
#if defined(CX_IOS)
#include <os/os_sync_wait_on_address.h>
#elif defined(__APPLE__)
extern int __ulock_wait(uint32_t operation, void* addr, uint64_t value, uint32_t timeout_us);
extern int __ulock_wake(uint32_t operation, void* addr, uint64_t wake_value);
#define CX_UL_COMPARE_AND_WAIT 1u
#define CX_ULF_WAKE_ALL 0x100u
#else
#include <linux/futex.h>
#include <sys/syscall.h>
#endif
#endif

#ifdef _WIN32
int cx_os_thread(HANDLE* thread, LPTHREAD_START_ROUTINE run, void* arg);
int cx_os_thread_hidden(HANDLE* thread, LPTHREAD_START_ROUTINE run, void* arg);
#else
int cx_os_thread(pthread_t* thread, void* (*run)(void*), void* arg);
int cx_os_thread_hidden(pthread_t* thread, void* (*run)(void*), void* arg);
#endif

#include "calx_probe.h"

/* Only a program that uses std.schedule is built with CX_SCHED: no other pays for asking, and there
 * these are never set. */
#ifdef CX_SCHED
/* Where what a thread of a check's prints goes, in place of the program's output, or null. */
static _Thread_local void (*par_sink)(int stream, const void* p, size_t n);
/* What this thread's loops choose the order of their iterations by, or 0 for the order they're in.
 * The loops run on this thread alone then, an iteration at a time. */
static _Thread_local cx_u64 par_order;
/* In calx_sched.c: whether this thread has the checker, and giving it back if so. */
int cx_sched_claimed(void);
void cx_sched_release(void);
#else
#define par_sink 0
#define par_order 0
#define par_nth(i, n) (i)
#endif

/* Shared internal symbol mapping between calx_rt.c and calx_rt_par.c */
#define to_stderr cx_rt_to_stderr
#define fmt_to cx_rt_fmt_to
#define par_buffered cx_rt_par_buffered
#define par_depth cx_rt_par_depth
#define plugin_poll_result cx_rt_plugin_poll_result
#define poll_later cx_rt_poll_later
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
#ifdef CX_SCHED
    int ordered; /* its chunks go in the order its owner chose, all on that thread */
#endif
} par_job;

/* A worker's completion line and its notification address. Only the worker writes `in`:
 * the top job's `word << 32`, plus 1 and the chunks run once it has none left, or 0 outside it. */
typedef struct {
    PAR_SHARED cx_u64 in;
    PAR_SHARED cx_u32 ticket; /* odd: top job's word; even: preceding job, inner work only */
    cx_u32 parked;
    cx_u32* active;
    cx_u32 bit;
#ifdef _WIN32
    HANDLE thread; /* the worker's, for the thread that ends it */
#else
    pthread_t thread;
#endif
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
    PAR_SHARED cx_u32 busy;          /* a program's pool, or a library's main one: a thread runs a loop on it */
    PAR_SHARED cx_u32 busy_sleepers; /* threads asleep waiting for it */
    PAR_SHARED cx_u32 alive;         /* workers that haven't stopped */
    cx_u32 stop;                     /* its workers stop */
    /* How long workers spin waiting for the next loop, and whether the running top job's site
     * opened inner jobs the last time it ran; only the owner writes them, and only when they
     * change, so back-to-back loops never bounce this cache line (CLX-658). */
    PAR_SHARED cx_u32 spin;
    cx_u32 nested;
    cx_u32 invited; /* the current job has invited its spare workers to help inner jobs */
    PAR_SHARED cx_u64 offer; /* sparse top job's word and remaining worker slots */
    cx_u32 offer_width;
    PAR_SHARED cx_u32 opened; /* inner jobs opened, ever */
    /* Owner-only fields on their own cache line, away from worker reads. */
    PAR_SHARED cx_u64 closed_at; /* when the last top job closed, by `cx_clock_ns`, or 0 */
    par_line** lines;            /* each worker's, by its number, which only the owner reads */
    cx_usize lines_cap;
    cx_usize started;            /* worker threads started */
    /* What's from here on stays when a forked process empties the pool (`par_here`). */
    cx_usize target; /* threads to use, its owner included; 0 in the main pool until set or read */
#if defined(CX_STATICLIB) && !defined(_WIN32)
    pid_t pid; /* the process that uses it, 0 before any, or its negative while that empties it */
#endif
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
#ifdef CX_SCHED
/* The pool of this thread's own, for loops of a check's or in a chosen order (`par_checked`). */
static _Thread_local struct par_pool* own;
void cx_sched_thread_ends(void);
#endif
/* The program's pool this thread has taken to run a loop on, or a library's main one, which a panic
 * in a static library gives back (CLX-407). */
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
static void par_wake(cx_u32* word) { (syscall)(SYS_futex, word, FUTEX_WAKE_PRIVATE, INT_MAX, NULL, NULL, 0); }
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
            (syscall)(SYS_futex, line->epoch, FUTEX_WAKE_BITSET | FUTEX_PRIVATE_FLAG, INT_MAX, NULL, NULL, mask);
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

void par_write(int stream, const void* p, size_t n) {
#ifdef CX_SCHED
    if (!par_cur) {
        par_sink(stream, p, n);
        return;
    }
#endif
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
            if (par_cur || par_sink) {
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

#ifdef CX_SCHED
/* The chunk that goes `i`th of `n`: each goes once, since the step has no factor `n` has. */
static cx_u64 par_nth(cx_u64 i, cx_u64 n) {
    cx_u64 step = par_order % n;
    for (;; step++) {
        cx_u64 a = n, b = step % n;
        while (b) {
            cx_u64 r = a % b;
            a = b;
            b = r;
        }
        if (a == 1) break;
    }
    /* Both factors are below n, which fits in 31 bits (see par_run), and the offset is
     * 32 bits. Use ordinary 64-bit remainder even on Windows without a 128-bit runtime. */
    return (i * (step % n) + (par_order >> 32)) % n;
}
#endif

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
        cx_u64 c = par_order ? par_nth(lo, j->chunks) : lo;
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
    par_buffered = was != 0 || par_sink;
    /* The owner's never changed, and a helper that panics may be reading them. */
    if (!owner) {
        my_ctx.outer = was_outer;
        my_ctx.outer_depth = was_outer_depth;
    }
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
#ifdef CX_SCHED
        /* Those that hadn't had their turn never run: this thread is the one that would. */
        if (p->top.ordered) break;
#endif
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

CX_COLD void par_panicked(void);

#ifdef CX_SCHED
static void par_aligned_free(void* q);
/* An inner job whose chunks go in a chosen order, which `par_inner` made. */
static void par_ordered_free(par_job* j) {
    free(j->done);
    free(j->outs);
    par_aligned_free(j->ranges);
    par_aligned_free(j);
}
#endif

/* After a panic in the inner job `j`, on its owner: once its helpers have left, so every chunk
 * before the one that panicked has run, writes their output and that chunk's into the chunk
 * that opened `j`, and panics there. */
static CX_COLD void par_end_inner(par_job* j) {
    par_pool* p = j->pool;
    par_close(j);
#ifdef CX_SCHED
    if (!j->ordered)
#endif
    __atomic_fetch_and(&p->open, ~((cx_u64)1 << j->slot), __ATOMIC_RELEASE);
    par_drain(j);
    par_cur = j->up;
    par_chunk = j->up_chunk;
    par_owner = j->up_owner;
    par_buffered = 1;
    par_replay(j, __atomic_load_n(&j->panic, __ATOMIC_ACQUIRE) + 1);
#ifdef CX_SCHED
    /* What those after it that had their turn before it printed isn't written. */
    for (cx_u64 c = 0; j->ordered && c < j->chunks; c++) {
        if (j->outs[c]) free(j->outs[c]->p);
        free(j->outs[c]);
        j->outs[c] = 0;
    }
#endif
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
#ifdef CX_SCHED
    if (j->ordered) {
        int caught = j->caught;
        par_ordered_free(j);
        if (caught && catch_here()) lib_finish();
        par_panicked();
    }
#endif
    __atomic_fetch_and(&p->taken, ~((cx_u64)1 << j->slot), __ATOMIC_RELEASE);
    /* `isolate` in the chunk that opened the loop takes it there (CLX-535). */
    if (j->caught && catch_here()) lib_finish();
    par_panicked();
}

CX_COLD void par_panicked(void) {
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
#ifdef CX_SCHED
    /* A check it was running is over before the loop's owner can go on. */
    cx_sched_release();
#endif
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
#ifdef CX_SCHED
    cx_u64 par_order;
    int checks; /* whether this thread has std.schedule's checker */
#endif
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
CX_COLD void lib_give_up(const char* at, const char* why) {
    fprintf(stderr, "panic at %s: %s\n", at, why);
    fflush(stderr);
    end_now(101);
}

void lib_panic_begin(const char* at) {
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

void lib_trace_begin(void) { panic_cap->part = 2; }

/* The innermost point is `isolate`'s, and in the chunk of a `parallel for` this thread is running,
 * or outside one if it's in none, so a panic here comes back to it. */
int catch_here(void) {
    lib_catch* k = lib_top;
    return k && catch_isolating(k) && k->state.host_plug_overflow == host_plug_overflow &&
           k->state.par_cur == par_cur && (!par_cur || k->state.par_chunk == par_chunk);
}

/* Whether a point on this thread takes a panic now, in a program: `isolate`'s, where it is or at
 * the end of the loops it's around. */
int catch_takes(void) {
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
    /* calx_armv7.c's walk gives it as a call's return address, a byte on. */
    while (i < n && (uintptr_t)frames[i] != pc && (uintptr_t)frames[i] != pc + 1) i++;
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
#elif defined(__arm__)
    /* A big frame isn't touched as it's made here, so the first to is often the C library's function
     * that clears or fills an array in it. They hold nothing a jump out would leave taken. */
    if (context && (pc - (uintptr_t)memset < 1024 || pc - (uintptr_t)memcpy < 1024 || pc - (uintptr_t)memmove < 1024)) {
        return cx_trace_calx_pc((uintptr_t)((ucontext_t*)context)->uc_mcontext.arm_lr - 1);
    }
#endif
    return 0;
}
#endif

/* A stack overflowed at `pc`, in the handler: the panic is caught if `isolate` would take it, no
 * lock of the runtime's is held, and the instruction is in code compiled from Calx, by its line.
 * Otherwise it ends the program, as it does outside `isolate`. */
void catch_overflow(uintptr_t pc, void* context) {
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

void lib_context_line(const char* s) { cap_text(lib_context_to, LIB_CONTEXT, &lib_context_len, s, strlen(s)); }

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

/* The last run a thread of which panicked, also once the run had stopped. What that thread had hold of
 * may never be given back. */
static cx_u32 lib_panicked_run;
extern void (*cx_staticlib_wake_sync)(void);

void lib_forget_panic(void) {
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
    int late = !first && mine > lib_panicked_run;
    if (mine > lib_panicked_run) __atomic_store_n(&lib_panicked_run, mine, __ATOMIC_SEQ_CST);
    void (*hook)(void*, const calx_panic*) = lib_hook;
    void* ctx = lib_hook_ctx;
    lib_lock_give();
    if (first) lib_tell_threads();
    /* The threads were told before this panic, so one that waits for a lock went on waiting. */
    void (*wake)(void) = late ? __atomic_load_n(&cx_staticlib_wake_sync, __ATOMIC_SEQ_CST) : 0;
#ifdef _WIN32
    if (cx_rt_os_ending()) wake = 0;
#endif
    if (wake) wake();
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
int catch_return(void* context) {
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
CX_COLD void lib_finish(void) {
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
CX_COLD void catch_fatal_end(void) {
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

#ifdef CX_SCHED
static void par_own_done(void);
#endif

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
#ifdef CX_SCHED
    s->par_order = par_order;
    s->checks = cx_sched_claimed();
#endif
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
#ifdef CX_SCHED
    par_order = s->par_order;
    /* A check that was running since then is over. */
    if (!s->checks) cx_sched_release();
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
#ifdef CX_SCHED
    par_own_done();
#endif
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

#ifdef CX_SCHED
/* For calx_sched.c: runs `run(arg)`, a thread of a check's, with what it prints given to `sink` and
 * its loops' iterations in the order `order` gives: 1 if it returned, 0 if it panicked or left. */
typedef struct {
    void (*run)(void*);
    void* arg;
} sched_call;
static _Thread_local lib_catch* sched_catch;
static void sched_enter(void* p) {
    sched_call* c = (sched_call*)p;
    sched_catch = lib_top;
    c->run(c->arg);
}
int cx_sched_run(void (*run)(void*), void* arg, void (*sink)(int, const void*, size_t), cx_u64 order) {
    sched_call c = {run, arg};
    par_sink = sink;
    par_buffered = 1;
    par_order = order;
    return lib_run(CATCH_ISOLATE, NULL, sched_enter, &c);
}
/* This thread's name, which a loop's iterations can't ask for. */
const char* cx_sched_name(void) { return thread_name; }
/* Out of that run, from wherever this thread is in it, past any `isolate`. What it holds stays
 * allocated, as after a panic that's caught. */
CX_COLD void cx_sched_leave(void) {
    __atomic_store_n(&catch_ever, 1, __ATOMIC_RELEASE);
    lib_top = sched_catch;
    lib_jump();
}

/* Declared by std/schedule.calx: the order this thread's loops run their iterations in from now on,
 * by a number, or as they're written for 0. Gives what it was. */
CX_FN(cx_u64, cx_parallel_order, (cx_u64 order));
cx_u64 cx_parallel_order(cx_u64 order) {
    cx_u64 was = par_order;
    par_order = order;
    return was;
}
#endif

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

cx_u64* host_interrupt_position(void) { return host_poll_position; }

cx_u64* cx_plugin_set_interrupt_timing(cx_u64* timing) {
    cx_u64* old = host_interrupt_timing;
    host_interrupt_timing = timing;
    return old;
}

cx_u64* host_timing(void) { return host_interrupt_timing; }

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
    cx_i32 r = (d->bind)(&host_rt);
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
        (host->raise)();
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

const ctx_list* catch_context(void) { return catch_caught ? &catch_caught->context : 0; }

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

/* For calx_sync.c: whether a thread of the run this one works for, or of a later one, has panicked. */
int cx_staticlib_panicked(void) { return cx_staticlib_run_now() <= __atomic_load_n(&lib_panicked_run, __ATOMIC_SEQ_CST); }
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
#ifndef CX_STATICLIB
    if (!cx_rt_main_thread) {
        cx_panic_begin("std.pool.set_workers");
        panic_text("can't change the number of workers on a thread C started, whose loops run on it alone");
        cx_panic_end();
    }
#endif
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
#else
        pthread_t h;
#endif
        if (cx_os_thread(&h, par_thread, s)) par_fail("panic at <parallel>: can't start a worker thread\n");
        line->thread = h;
        p->started++;
    }
}

/* Ends `p`'s workers, once no loop runs on it, which its caller has taken. Another loop on it starts
 * new ones. When this returns, none of them runs any of this code, so a host can unload it. */
static void par_end_workers(par_pool* p) {
    __atomic_store_n(&p->stop, 1, __ATOMIC_SEQ_CST);
    par_notify(p, 0, p->started, 0, 1, 0);
    for (unsigned spins = 0; __atomic_load_n(&p->alive, __ATOMIC_SEQ_CST); spins++) {
        if (spins < 4096) par_pause();
        else par_yield();
    }
#ifdef _WIN32
    /* They're past everything here, and hold a library's DLL until they've ended. A thread's end
     * waits for the loader's lock, which a host that shuts a library down from its `DllMain` holds,
     * so this doesn't wait for good. */
    ULONGLONG until = GetTickCount64() + 2000;
#endif
    for (cx_usize k = 0; k < p->started; k++) {
#ifdef _WIN32
        ULONGLONG now = GetTickCount64();
        WaitForSingleObject(p->lines[k]->thread, now < until ? (DWORD)(until - now) : 0);
        CloseHandle(p->lines[k]->thread);
#else
        pthread_join(p->lines[k]->thread, NULL);
#endif
        par_aligned_free(p->lines[k]);
    }
    free(p->lines);
    p->lines = NULL;
    p->lines_cap = p->started = 0;
    __atomic_store_n(&p->stop, 0, __ATOMIC_SEQ_CST);
}

/* What a job keeps from one loop to the next. */
static void par_free_job(par_job* j) {
    free(j->done);
    free(j->outs);
    if (j->ranges) par_aligned_free(j->ranges);
    j->done = NULL;
    j->outs = NULL;
    j->ranges = NULL;
    j->cap = 0;
    j->ranges_cap = 0;
}

static void par_free_jobs(par_pool* p) {
    par_free_job(&p->top);
    for (int k = 0; k < PAR_NESTED; k++) par_free_job(&p->nest[k]);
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
    if (chunk == 0 || par_order) chunk = 1;
#ifdef CX_SCHED
    j->ordered = par_order != 0;
    /* The owner of an inner job may be any of the pool's threads, and only it runs the chunks. */
    if (j->ordered && !spread) threads = (cx_usize)par_slot + 1;
#endif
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
    /* A worker that helped with the last loop may still look at it, before it sees that loop is over. */
    __atomic_store_n(&j->panic, PAR_NONE, __ATOMIC_RELAXED);
    j->caught = catch_job();
    j->cap_chunk = PAR_NONE;
    j->ctx_owner = &my_ctx;
    j->ctx_depth = my_ctx.depth;
}

/* Iterations `base` to `base + n` of a loop inside a chunk of `p`, on a slot of its own that idle
 * threads help with. Returns 0 if every slot is taken. Never inlined, so a stack trace finds
 * where the loop starts. */
static __attribute__((noinline)) int par_inner(par_pool* p, cx_u64 base, cx_u64 n, par_body body, void* ctx, cx_usize threads, cx_u64 cost, par_meter* m) {
#ifdef CX_SCHED
    if (par_order) {
        /* Nobody helps with it, so it takes none of the slots, and there can be any number. */
        par_job* o = par_aligned(sizeof *o);
        memset(o, 0, sizeof *o);
        par_setup(p, o, base, n, body, ctx, threads, 0, cost);
        o->up = par_cur;
        o->up_chunk = par_chunk;
        o->up_owner = par_owner;
        o->word = 1;
        par_claim(o, 1, m);
        par_replay(o, o->chunks);
        par_ordered_free(o);
        return 1;
    }
#endif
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
#ifdef CX_SCHED
        /* A top job in a chosen order starts no workers, so there are those of earlier loops. */
        if (p->top.ordered && threads - 1 > p->started) threads = p->started + 1;
#endif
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
    if (!par_order || site) par_learn(site, body, m.ticks, m.iters);
}

#if defined(CX_STATICLIB) && !defined(_WIN32)
/* Before a thread takes `p`. In a process a host forked, neither the workers nor a thread that had the
 * pool is there, only what they left in it: the first thread to come empties it, rather than wait for
 * them, so that it's as a new one. It frees nothing, as one of them could have been about to. */
static void par_here(par_pool* p) {
    pid_t me = getpid();
    for (;;) {
        pid_t was = __atomic_load_n(&p->pid, __ATOMIC_ACQUIRE);
        if (was == me) return;
        if (was == -me) {
            par_yield();
            continue;
        }
        if (!__atomic_compare_exchange_n(&p->pid, &was, was ? -me : me, 0, __ATOMIC_ACQ_REL, __ATOMIC_RELAXED)) continue;
        if (!was) return;
        memset(p, 0, offsetof(par_pool, target));
        p->top.panic = PAR_NONE;
        __atomic_store_n(&p->pid, me, __ATOMIC_RELEASE);
        return;
    }
}
#else
#define par_here(p) ((void)0)
#endif

/* Waits until no other thread runs a loop on `p`, and takes it. */
static void par_take(par_pool* p) {
    par_here(p);
    for (unsigned spins = 0;; spins++) {
        cx_u32 was = 0;
        if (CX_PROBED(LOCKS, __atomic_compare_exchange_n(&p->busy, &was, 1, 0, __ATOMIC_ACQUIRE, __ATOMIC_RELAXED))) return;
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

#ifdef CX_STATICLIB
/* Any thread of the host's can call in and run a loop, but one at a time runs one on the main pool.
 * Another's runs on that thread alone, with the same result, rather than wait: what the first one's
 * chunks call could be waiting for it. So do the loops of a call still going as the library stops,
 * whose workers are ending. */
static int par_take_main(par_pool* p) {
    par_here(p);
    cx_u32 was = 0;
    if (!CX_PROBED(LOCKS, __atomic_compare_exchange_n(&p->busy, &was, 1, 0, __ATOMIC_ACQUIRE, __ATOMIC_RELAXED))) return 0;
    if (__atomic_load_n(&lib_runs, __ATOMIC_ACQUIRE) > __atomic_load_n(&lib_stopped, __ATOMIC_SEQ_CST)) return 1;
    par_give(p);
    return 0;
}

#ifdef _WIN32
/* Whether the process is ending. Windows has ended every other thread by then, wherever it was, so
 * none is left to end a loop or to say it has stopped. */
int cx_rt_os_ending(void) {
    typedef BOOLEAN(NTAPI * ending_fn)(void);
    HMODULE ntdll = GetModuleHandleW(L"ntdll.dll");
    ending_fn ending = ntdll ? (ending_fn)(void*)GetProcAddress(ntdll, "RtlDllShutdownInProgress") : NULL;
    return ending && ending();
}
#endif

/* As the library stops: ends the main pool's workers, after the loop another thread is running on it.
 * Not from inside a loop of the library's own, which would wait for itself, nor from a host's
 * `DllMain` or static destructor as the process ends, when there's nothing left to wait for. */
void cx_rt_par_end_main(void) {
    if (par_depth) return;
#ifdef _WIN32
    if (cx_rt_os_ending()) return;
#endif
    par_take(&par_main);
    par_end_workers(&par_main);
    par_free_jobs(&par_main);
    par_give(&par_main);
}
#endif

/* `n` iterations of `body` on `p`, on `threads` threads: a loop of its own, or one inside a chunk
 * of `p`'s, or on this thread when it has one thread, one iteration, or every inner slot taken,
 * or looks like little work. */
static void par_run(par_pool* p, cx_usize threads, cx_u64 n, par_body body, void* ctx) {
    cx_u64 base = 0;
    par_site* site = 0;
    /* A loop inside one this thread runs alone, outside a chunk, runs on the same pool. */
    par_pool* home = par_home;
    if (!par_cur) par_home = p;
    if (threads > 1 && n > 1 && !par_order) {
        site = par_site_of(body);
        if (par_cheap(par_cost(site, body))) base = par_alone(site, n, body, ctx);
    }
    par_meter m = {0, 0};
    if (base == n) {
    } else if (par_order && n > 1) {
        /* Each iteration gets its own chunk. PAR_JOINED occupies the high bit of the
         * range's lower endpoint, which must be able to advance all the way to n. */
        if (n > INT32_MAX) cx_panic_text("<parallel>", "too many iterations to choose an order for");
        if (!par_cur) par_top(p, 1, 0, n, body, ctx, 0);
        else par_inner(p, 0, n, body, ctx, 1, 0, &m);
    } else if (threads <= 1 || n == 1 || (par_cur && !par_inner(p, base, n - base, body, ctx, threads, site ? par_cost(site, body) : 0, &m))) {
        par_depth++;
        body(ctx, base, n);
        par_depth--;
    } else if (par_cur) {
        par_learn(site, body, m.ticks, m.iters);
#ifdef CX_STATICLIB
    } else if (p == &par_main && par_taken != p) {
        if (par_take_main(p)) {
            par_pool* was = par_taken;
            par_taken = p;
            par_top(p, threads, base, n, body, ctx, site);
            par_taken = was;
            par_give(p);
        } else {
            par_depth++;
            body(ctx, base, n);
            par_depth--;
        }
#endif
    } else {
        par_top(p, threads, base, n, body, ctx, site);
    }
    par_home = home;
}

#ifdef CX_SCHED
/* A thread of a check's runs its loops on a pool of its own, with no workers: it can be stopped
 * between two of a loop's steps while another runs one of its own. So does one whose loops run in a
 * chosen order, unless it's a program's main thread, whose pool the main one is. Nothing uses the pool as
 * a loop that's inside no other starts, so what a run that was cut short left in it goes. */
static par_pool* par_pool_alloc(void);
static par_pool* par_checked(void) {
    if (!own) {
        own = par_pool_alloc();
        own->target = 1;
        own->top.panic = PAR_NONE;
    }
    own->taken = own->open = 0;
    own->top.word &= ~1u;
    for (int k = 0; k < PAR_NESTED; k++) {
        own->nest[k].word &= ~1u;
        own->nest[k].active = 0;
    }
    return own;
}

/* The runtime hears of the end of a thread `Thread.spawn` started, and frees its pool then
 * (`cx_sched_thread_ends`), but not of one C started, so that one's goes once no loop is on it. */
static void par_own_done(void) {
    if (own && !par_service && !par_sink && par_home != own) cx_sched_thread_ends();
}
#endif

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
    /* The main pool is the main thread's, so any other runs its loops alone, whether `Thread.spawn` or
     * C started it, unless it runs one on a pool of the program's. A library has no main thread: one of
     * its host's at a time has the pool (`par_take_main`). */
#ifdef CX_STATICLIB
    int alone = par_service;
#else
    int alone = !cx_rt_main_thread && !par_cur;
#endif
#ifdef CX_SCHED
#ifdef CX_STATICLIB
    int apart = !par_cur;
#else
    int apart = alone;
#endif
    if (p == &par_main && (par_sink || (par_order && apart))) p = par_checked();
#endif
    cx_usize threads = p != &par_main ? p->target : alone ? 1 : par_threads();
    par_run(p, threads, n, body, ctx);
#ifdef CX_SCHED
    par_own_done();
#endif
}

/* `parallel(pool) for` (CLX-71): the loop on the program's pool `pool`, a `par_pool*` as a number
 * in std.pool's `Pool`. Inside a chunk it runs as any loop there does, on the chunk's pool, so
 * its output and its panics go where the chunk's do, and inside a loop this thread runs alone it
 * runs on that loop's pool. Never inlined, and it calls on rather than jumping, so a stack trace
 * finds where the loop starts. */
__attribute__((noinline, disable_tail_calls)) void cx_parallel_on(cx_u64 pool, cx_u64 n, void (*body)(void* ctx, cx_u64 begin, cx_u64 end), void* ctx) {
    if (n == 0) return;
    if (par_cur || par_home || cx_in_plugin() || par_sink) {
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
    par_end_workers(p);
    par_free_jobs(p);
    par_aligned_free(p);
}

#ifdef CX_SCHED
/* For calx_thread.c, as a thread `Thread.spawn` started ends: frees the pool it had for loops in a
 * chosen order. */
void cx_sched_thread_ends(void) {
    if (own) cx_pool_close((cx_u64)(uintptr_t)own);
    own = 0;
}

/* For calx_sched.c: ends the process, past any `isolate`, saying why after what was printed. */
CX_COLD void cx_sched_fail(const char* what) {
    take_exit();
    flush_out();
    fputs(what, stderr);
    fflush(stderr);
    end_now(101);
}
#endif

