/* std.sync: what a thread sleeps on until another wakes it, and a debug build's check of the order
 * a program's threads take its locks in.
 *
 * Two things can be slept on. A word is any 32-bit number in memory: a thread sleeps while the word
 * holds what it saw there, and another changes the word and then wakes it, as Linux's futex does.
 * It costs nothing to have and a call to the system only to sleep and to wake, so it's what one
 * thread waits for another with. An event is an object of the system's, a HANDLE on Windows, an
 * eventfd on Linux and a pipe elsewhere, so a thread can sleep on several at once, among them ones
 * that a library or the system sets.
 *
 * Nothing here looks again after a while to see whether something has changed: a thread sleeps
 * until it's woken or its time is up.
 *
 * A thread of a static library that sleeps here is woken as the library stops, as one that waits on
 * a queue is (CLX-407), and told so.
 *
 * This file is compiled into a program only when it uses std.sync, or a module of std's that does.
 * In one that uses std.schedule too, it's compiled with CX_SCHED, and what a check's thread does
 * here is a step whose turn is chosen (calx_sched.c): it never sleeps in the system. */
#ifdef _WIN32
#define WIN32_LEAN_AND_MEAN
#include <windows.h>
#pragma comment(lib, "synchronization.lib")
#else
#define _GNU_SOURCE
#include <errno.h>
#include <fcntl.h>
#include <limits.h>
#include <poll.h>
#include <pthread.h>
#include <sched.h>
#include <time.h>
#include <unistd.h>
#ifdef __linux__
#include <linux/futex.h>
#include <sys/eventfd.h>
#include <sys/syscall.h>
#endif
#endif
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "calx_rt.h"

#if defined(CX_IOS)
#include <os/clock.h>
#include <os/os_sync_wait_on_address.h>
#elif defined(__APPLE__)
/* As calx_rt.c has them, which says why. */
extern int __ulock_wait(uint32_t operation, void* addr, uint64_t value, uint32_t timeout_us);
extern int __ulock_wake(uint32_t operation, void* addr, uint64_t wake_value);
#define CX_UL_COMPARE_AND_WAIT 1u
#define CX_ULF_WAKE_ALL 0x00000100u
#endif

#include "calx_probe.h"

int cx_in_parallel(void);
int cx_in_plugin(void);
CX_COLD void cx_panic_text(const char* at, const char* message);
#ifdef CX_STATICLIB
/* In calx_rt.c: whether the library this thread works for has stopped, and what wakes the threads
 * that sleep here once it has. */
int cx_staticlib_told(void);
extern void (*cx_staticlib_wake_sync)(void);
/* In calx_rt_par.c: whether a thread of it has panicked. */
int cx_staticlib_panicked(void);
#define TOLD() cx_staticlib_told()
#define PANICKED() cx_staticlib_panicked()
#else
#define TOLD() 0
#define PANICKED() 0
#endif

#ifdef CX_SCHED
/* In calx_sched.c: the run of a check's that this thread is in, or 0, and the steps it takes here. */
cx_u32 cx_sched_run_now(void);
cx_u32 cx_sched_object(void);
cx_i32 cx_sched_word_wait(const cx_u32* word, cx_u32 seen, cx_u64 ns);
void cx_sched_word_wake(const cx_u32* word, int all);
int cx_sched_lock_take(const cx_u32* word, cx_u32 id, int wait);
void cx_sched_lock_give(cx_u32 id);
void cx_sched_event_wait(const cx_u32* const* set, cx_usize n, cx_u32 id, cx_u64 ns);
void cx_sched_event_set(cx_u32 id);
void cx_sched_event_reset(cx_u32 id, const cx_u32* set);

/* What a run makes is that run's: one made outside would keep how it was left from one run to the
 * next, and one that's dropped later than its run is nobody's to wait for. */
static void run_check(cx_u32 run) {
    if (run != cx_sched_run_now()) {
        cx_panic_text("std.sync", run ? "an event or a lock that the body of a check of std.schedule made is used outside it"
                                      : "an event or a lock made outside what std.schedule runs can't be used inside it, "
                                        "since it would stay as one run left it for the next");
    }
}
#define SCHED(x) x
#else
#define SCHED(x)
#endif

/* What a wait gives. An index of an event is 0 or more. */
enum { WOKEN = 0, TIME_UP = -1, STOPPED = -2, NOT_ONE = -3 };
/* No time limit. */
#define FOREVER (~(cx_u64)0)

/* When a wait of `ns` from now ends. */
static cx_u64 end_of(cx_u64 ns) {
    if (ns == FOREVER) return FOREVER;
    cx_u64 now = cx_clock_ns();
    return ns >= FOREVER - now ? FOREVER : now + ns;
}

/* --- words --------------------------------------------------------------------------------- */

/* Sleeps while `*word` is `seen`, for `left` nanoseconds at most, and gives whether those ran out.
 * It can wake for no reason. */
#ifdef _WIN32
/* Rounded up to milliseconds, so it's never early by the rounding, and never what means forever. */
static DWORD ms_of(cx_u64 left) {
    if (left == FOREVER) return INFINITE;
    cx_u64 ms = left / 1000000 + (left % 1000000 != 0);
    return ms >= INFINITE ? INFINITE - 1 : (DWORD)ms;
}
static int word_sleep(cx_u32* word, cx_u32 seen, cx_u64 left) {
    return !WaitOnAddress(word, &seen, sizeof seen, ms_of(left)) && GetLastError() == ERROR_TIMEOUT;
}
static void word_wake(cx_u32* word, int all) {
    if (all) WakeByAddressAll(word);
    else WakeByAddressSingle(word);
}
#elif defined(CX_IOS)
static int word_sleep(cx_u32* word, cx_u32 seen, cx_u64 left) {
    int r = left == FOREVER ? os_sync_wait_on_address(word, seen, sizeof seen, OS_SYNC_WAIT_ON_ADDRESS_NONE)
                            : os_sync_wait_on_address_with_timeout(word, seen, sizeof seen, OS_SYNC_WAIT_ON_ADDRESS_NONE,
                                                                   OS_CLOCK_MACH_ABSOLUTE_TIME, left ? left : 1);
    return r < 0 && errno == ETIMEDOUT;
}
static void word_wake(cx_u32* word, int all) {
    if (all) os_sync_wake_by_address_all(word, sizeof *word, OS_SYNC_WAKE_BY_ADDRESS_NONE);
    else os_sync_wake_by_address_any(word, sizeof *word, OS_SYNC_WAKE_BY_ADDRESS_NONE);
}
#elif defined(__APPLE__)
static int word_sleep(cx_u32* word, cx_u32 seen, cx_u64 left) {
    /* In microseconds, where 0 is forever. */
    cx_u64 us = left / 1000 + (left % 1000 != 0);
    int r = __ulock_wait(CX_UL_COMPARE_AND_WAIT, word, seen, left == FOREVER ? 0 : us > UINT32_MAX ? UINT32_MAX : us ? (uint32_t)us : 1);
    return r < 0 && errno == ETIMEDOUT;
}
static void word_wake(cx_u32* word, int all) { __ulock_wake(CX_UL_COMPARE_AND_WAIT | (all ? CX_ULF_WAKE_ALL : 0), word, 0); }
#else
static struct timespec span_of(cx_u64 left) {
    /* What a `time_t` of 32 bits holds is 68 years. */
    cx_u64 s = left / 1000000000u;
    return (struct timespec){.tv_sec = (time_t)(s > INT32_MAX ? INT32_MAX : s), .tv_nsec = (long)(left % 1000000000u)};
}
static int word_sleep(cx_u32* word, cx_u32 seen, cx_u64 left) {
    struct timespec t = span_of(left);
    return syscall(SYS_futex, word, FUTEX_WAIT_PRIVATE, seen, left == FOREVER ? NULL : &t, NULL, 0) < 0 && errno == ETIMEDOUT;
}
/* In brackets, so that std.probe doesn't count it: waking isn't waiting. */
static void word_wake(cx_u32* word, int all) { (syscall)(SYS_futex, word, FUTEX_WAKE_PRIVATE, all ? INT_MAX : 1, NULL, NULL, 0); }
#endif

#if defined(CX_STATICLIB) || !(defined(_WIN32) || defined(__linux__))
static void yield_now(void) {
#ifdef _WIN32
    SwitchToThread();
#else
    sched_yield();
#endif
}
#endif

/* --- a lock for what this file keeps --------------------------------------------------------- */

#if defined(CX_STATICLIB) || defined(CX_DEBUG)
static cx_u32 own_word;
static void own_take(void) {
    cx_u32 was = 0;
    if (!CX_PROBED(LOCKS, __atomic_compare_exchange_n(&own_word, &was, 1, 0, __ATOMIC_ACQUIRE, __ATOMIC_RELAXED))) {
        while (__atomic_exchange_n(&own_word, 2, __ATOMIC_ACQUIRE)) word_sleep(&own_word, 2, FOREVER);
    }
    CX_CRIT_ENTER();
}
static void own_give(void) {
    CX_CRIT_LEAVE();
    if (__atomic_exchange_n(&own_word, 0, __ATOMIC_RELEASE) == 2) word_wake(&own_word, 0);
}
#endif

/* --- events -------------------------------------------------------------------------------- */

/* `MANUAL` stays set until it's reset, and wakes every thread that waits for it. `AUTO` wakes one,
 * which takes it. `GIVEN` is an object that isn't the program's to set, only to wait for. */
enum { AUTO = 0, MANUAL = 1, GIVEN = 2 };

struct cx_sync_event {
    cx_u32 owners;
    cx_u32 kind;
#ifdef CX_SCHED
    cx_u32 run, id, is_set; /* the run that made it, where it's only this and no object */
#endif
#ifdef _WIN32
    HANDLE h;
#else
    int from; /* what's polled and read */
#ifndef __linux__
    int to;     /* the pipe's other end */
    cx_u32 set; /* whether it's set: the byte in the pipe only says so to `poll` */
#endif
#endif
};
typedef struct cx_sync_event event;

/* The system's object. Gives whether there was one to have. */
static int object_new(event* e) {
#ifdef _WIN32
    e->h = CreateEventW(NULL, e->kind == MANUAL, FALSE, NULL);
    return e->h != NULL;
#elif defined(__linux__)
    e->from = eventfd(0, EFD_NONBLOCK | EFD_CLOEXEC);
    return e->from >= 0;
#else
    int fd[2];
    if (pipe(fd)) return 0;
    for (int i = 0; i < 2; i++) {
        fcntl(fd[i], F_SETFL, O_NONBLOCK);
        fcntl(fd[i], F_SETFD, FD_CLOEXEC);
    }
    e->from = fd[0];
    e->to = fd[1];
    /* The library's stop event is freed while it's set, and made again. */
    e->set = 0;
    return 1;
#endif
}

static void object_free(event* e) {
#ifdef _WIN32
    CloseHandle(e->h);
#else
    close(e->from);
#ifndef __linux__
    close(e->to);
#endif
#endif
}

static void object_set(event* e) {
#ifdef _WIN32
    SetEvent(e->h);
#elif defined(__linux__)
    cx_u64 one = 1;
    while (write(e->from, &one, sizeof one) < 0 && errno == EINTR) {
    }
#else
    if (__atomic_exchange_n(&e->set, 1, __ATOMIC_ACQ_REL)) return;
    while (write(e->to, "", 1) < 0 && errno == EINTR) {
    }
#endif
}

#ifndef _WIN32
/* Whether it's set, though `poll` may not say so yet: a pipe's byte comes just after. */
static int object_is_set(const event* e) {
#ifdef __linux__
    (void)e;
    return 0;
#else
    return e->kind != GIVEN && __atomic_load_n(&e->set, __ATOMIC_ACQUIRE);
#endif
}
#endif

/* Takes the event's being set away, and gives whether it was. */
static int object_take(event* e) {
#ifdef _WIN32
    return WaitForSingleObject(e->h, 0) == WAIT_OBJECT_0 && (e->kind != MANUAL || ResetEvent(e->h));
#elif defined(__linux__)
    cx_u64 n;
    ssize_t got;
    while ((got = read(e->from, &n, sizeof n)) < 0 && errno == EINTR) {
    }
    return got == (ssize_t)sizeof n;
#else
    if (!__atomic_exchange_n(&e->set, 0, __ATOMIC_ACQ_REL)) return 0;
    /* The thread that set it writes its byte just after, so it's there or about to be. */
    char byte;
    while (read(e->from, &byte, 1) != 1) yield_now();
    return 1;
#endif
}

static void event_check(void) {
    if (cx_in_plugin()) {
        cx_panic_text("std.sync", "a plugin's call can't make an event or a lock, which would outlive its heap");
    }
}

static event* event_make(cx_u32 kind) {
    event* e = (event*)cx_alloc(sizeof *e);
    memset(e, 0, sizeof *e);
    e->owners = 1;
    e->kind = kind;
    return e;
}

cx_usize cx_sync_event_new(cx_bool manual) {
    event_check();
    event* e = event_make(manual ? MANUAL : AUTO);
    SCHED(if ((e->run = cx_sched_run_now())) {
        e->id = cx_sched_object();
        return (cx_usize)(uintptr_t)e;
    })
    if (!object_new(e)) cx_panic_text("std.sync", "the system has no more events to give");
    return (cx_usize)(uintptr_t)e;
}

/* An object that something else made and sets: a HANDLE that can be waited for, or a file
 * descriptor that can be read once it's set. It's never closed here. */
cx_usize cx_sync_event_given(cx_u64 object) {
    event_check();
    SCHED(if (cx_sched_run_now()) {
        cx_panic_text("std.sync", "std.schedule can't choose when an event that the system sets is set, so the body of a "
                                  "check can't wait for one");
    })
    event* e = event_make(GIVEN);
#ifdef _WIN32
    e->h = (HANDLE)(uintptr_t)object;
#else
    e->from = (int)object;
#endif
    return (cx_usize)(uintptr_t)e;
}

cx_u64 cx_sync_event_object(cx_usize at) {
    event* e = (event*)(uintptr_t)at;
    SCHED(if (e->run) {
        cx_panic_text("std.sync", "an event made in the body of a check of std.schedule isn't an object of the system's");
    })
#ifdef _WIN32
    return (cx_u64)(uintptr_t)e->h;
#else
    return (cx_u64)e->from;
#endif
}

void cx_sync_event_share(cx_usize at) { __atomic_add_fetch(&((event*)(uintptr_t)at)->owners, 1, __ATOMIC_RELAXED); }

void cx_sync_event_drop(cx_usize at) {
    event* e = (event*)(uintptr_t)at;
    if (__atomic_sub_fetch(&e->owners, 1, __ATOMIC_ACQ_REL)) return;
    int object = e->kind != GIVEN;
    SCHED(if (e->run) object = 0;)
    if (object) object_free(e);
    cx_free(e, sizeof *e);
}

void cx_sync_event_set(cx_usize at) {
    event* e = (event*)(uintptr_t)at;
    SCHED(if (e->run || cx_sched_run_now()) {
        run_check(e->run);
        cx_sched_event_set(e->id);
        e->is_set = 1;
        return;
    })
    if (e->kind != GIVEN) object_set(e);
}

cx_bool cx_sync_event_reset(cx_usize at) {
    event* e = (event*)(uintptr_t)at;
    SCHED(if (e->run || cx_sched_run_now()) {
        run_check(e->run);
        cx_sched_event_reset(e->id, &e->is_set);
        cx_u32 was = e->is_set;
        e->is_set = 0;
        return was != 0;
    })
    return e->kind != GIVEN && object_take(e);
}

/* --- a static library's end ------------------------------------------------------------------ */

#ifdef CX_STATICLIB
/* The threads asleep here, so that each can be woken as the library stops. A word's sleeper can be
 * woken only once it's asleep, and nothing says when it is, so the waking goes on until the sleeper
 * has looked again, which it counts in `looks`, or is on its way out. The library's stopping is
 * stored before the waking reads `looks`, and a sleeper counts before it asks whether the library has
 * stopped, so a count that has gone up means the sleeper has seen it. */
typedef struct sleeper {
    cx_u32* word; /* null for one that waits for events */
    cx_u32 looks;
    cx_u32 leaving;
    struct sleeper* prev;
    struct sleeper* next;
} sleeper;
static sleeper* sleepers;
/* Set while the library's stopping, and waited for with every event. */
static event stop_event;
static int stop_event_made;

/* With own held. A waiter can still have the handle in its wait set until it leaves.
 * Keep it across waits of a live run, but never across an unload. */
static void retire_stop_event(void) {
    if (!sleepers && stop_event_made) {
        object_free(&stop_event);
        stop_event_made = 0;
    }
}

#ifndef _WIN32
/* The process the sleepers are in, or 0 before the first. */
static pid_t sleepers_pid;
/* With own held. In a process a host forked, the threads that slept aren't there to look or to leave, and
 * the stop event is one the two processes share, so setting it here would wake the first one's. */
static void sleepers_here(void) {
    pid_t me = getpid();
    if (sleepers_pid == me) return;
    sleepers = 0;
    retire_stop_event();
    sleepers_pid = me;
}
#else
#define sleepers_here() ((void)0)
#endif

static void wake_sleepers(void) {
    own_take();
    sleepers_here();
    if (stop_event_made) object_set(&stop_event);
    for (sleeper* s = sleepers; s; s = s->next) {
        cx_u32 looks = __atomic_load_n(&s->looks, __ATOMIC_SEQ_CST);
        while (!__atomic_load_n(&s->leaving, __ATOMIC_SEQ_CST) && __atomic_load_n(&s->looks, __ATOMIC_SEQ_CST) == looks) {
            if (s->word) word_wake(s->word, 1);
            yield_now();
        }
    }
    /* Each has seen it, so a later run's threads can sleep on it. */
    retire_stop_event();
    if (stop_event_made) object_take(&stop_event);
    own_give();
}

static void sleeper_join(sleeper* s, cx_u32* word) {
    s->word = word;
    s->looks = 0;
    s->leaving = 0;
    s->prev = 0;
    own_take();
    sleepers_here();
    if (!word && !stop_event_made) {
        stop_event.kind = MANUAL;
        if (!object_new(&stop_event)) {
            own_give();
            cx_panic_text("std.sync", "the system has no more events to give");
        }
        stop_event_made = 1;
    }
    s->next = sleepers;
    if (sleepers) sleepers->prev = s;
    sleepers = s;
    own_give();
    __atomic_store_n(&cx_staticlib_wake_sync, wake_sleepers, __ATOMIC_SEQ_CST);
}

static void sleeper_leave(sleeper* s) {
    /* The waking may have the lock, and wait for this thread. */
    __atomic_store_n(&s->leaving, 1, __ATOMIC_SEQ_CST);
    own_take();
    if (s->prev) s->prev->next = s->next;
    else sleepers = s->next;
    if (s->next) s->next->prev = s->prev;
    if (!sleepers && TOLD()) retire_stop_event();
    own_give();
}
#define SLEEPER(s, word) \
    sleeper s;           \
    sleeper_join(&s, word)
#define SLEEPER_LOOKS(s) ((void)__atomic_add_fetch(&(s).looks, 1, __ATOMIC_SEQ_CST))
#define SLEEPER_LEAVES(s) sleeper_leave(&(s))
#else
#define SLEEPER(s, word) ((void)0)
#define SLEEPER_LOOKS(s) ((void)0)
#define SLEEPER_LEAVES(s) ((void)0)
#endif

/* --- waiting -------------------------------------------------------------------------------- */

cx_bool cx_sync_in_loop(void) { return cx_in_parallel() != 0; }

static void wait_check(void) {
    if (cx_in_parallel()) {
        cx_panic_text("std.sync", "a thread can't wait for another inside a `parallel for`, since what each iteration "
                                  "saw would depend on timing");
    }
}

/* Sleeps while `*word` is `seen`. Gives WOKEN once it isn't, or when a wake came, TIME_UP after
 * `ns`, or STOPPED. */
cx_i32 cx_sync_wait(cx_u32* word, cx_u32 seen, cx_u64 ns) {
    wait_check();
    SCHED(if (cx_sched_run_now()) return cx_sched_word_wait(word, seen, ns);)
    cx_u64 end = end_of(ns);
    int got = WOKEN;
    int slept = 0;
    SLEEPER(me, word);
    for (;;) {
        SLEEPER_LOOKS(me);
        if (__atomic_load_n(word, __ATOMIC_ACQUIRE) != seen) break;
        if (TOLD()) {
            got = STOPPED;
            break;
        }
        /* A wake that isn't for the word's having changed is the caller's to look into. It counts though
         * the time has run out since, as whoever woke this thread has woken no other. */
        if (slept) break;
        cx_u64 left = FOREVER;
        if (end != FOREVER) {
            cx_u64 now = cx_clock_ns();
            if (now >= end) {
                got = TIME_UP;
                break;
            }
            left = end - now;
        }
        slept = !word_sleep(word, seen, left);
    }
    SLEEPER_LEAVES(me);
    return got;
}

static void wake(cx_u32* word, int all) {
    SCHED(if (cx_sched_run_now()) {
        cx_sched_word_wake(word, all);
        return;
    })
    word_wake(word, all);
}
void cx_sync_wake_one(cx_u32* word) { wake(word, 0); }
void cx_sync_wake_all(cx_u32* word) { wake(word, 1); }

/* How many events a thread can wait for at once: what Windows can, but for the one that wakes a
 * static library's threads as it stops. */
#define EVENTS_MOST 63

cx_usize cx_sync_events_most(void) { return EVENTS_MOST; }

/* Waits for the first of `n` events that's set, and gives its index, taking it if it's one that
 * wakes one thread. With several set it's the lowest. */
cx_i32 cx_sync_wait_any(const cx_usize* events, cx_usize n, cx_u64 ns) {
    wait_check();
    if (n > EVENTS_MOST) cx_panic_text("std.sync", "a thread can wait for at most 63 events at once");
    SCHED({
        const cx_u32* set[EVENTS_MOST];
        int in = cx_sched_run_now() != 0;
        for (cx_usize i = 0; i < n; i++) {
            const event* e = (const event*)(uintptr_t)events[i];
            if (in || e->run) run_check(e->run);
            set[i] = &e->is_set;
        }
        if (in) {
            cx_sched_event_wait(set, n, n == 1 ? ((const event*)(uintptr_t)events[0])->id : 0, ns);
            for (cx_usize i = 0; i < n; i++) {
                event* e = (event*)(uintptr_t)events[i];
                if (!e->is_set) continue;
                if (e->kind == AUTO) e->is_set = 0;
                return (cx_i32)i;
            }
            return TIME_UP;
        }
    })
    cx_u64 end = end_of(ns);
    int got;
    cx_usize all = n;
#ifdef _WIN32
    HANDLE objects[EVENTS_MOST + 1];
    for (cx_usize i = 0; i < n; i++) objects[i] = ((const event*)(uintptr_t)events[i])->h;
#else
    struct pollfd objects[EVENTS_MOST + 1];
    for (cx_usize i = 0; i < n; i++) objects[i] = (struct pollfd){.fd = ((const event*)(uintptr_t)events[i])->from, .events = POLLIN};
#endif
    SLEEPER(me, NULL);
#ifdef CX_STATICLIB
#ifdef _WIN32
    objects[all++] = stop_event.h;
#else
    objects[all++] = (struct pollfd){.fd = stop_event.from, .events = POLLIN};
#endif
#endif
    for (;;) {
        SLEEPER_LOOKS(me);
        if (TOLD()) {
            got = STOPPED;
            break;
        }
        cx_u64 left = FOREVER;
        if (end != FOREVER) {
            cx_u64 now = cx_clock_ns();
            left = now >= end ? 0 : end - now;
        }
#ifdef _WIN32
        DWORD r = all ? WaitForMultipleObjects((DWORD)all, objects, FALSE, ms_of(left)) : (Sleep(ms_of(left)), WAIT_TIMEOUT);
        if (r < WAIT_OBJECT_0 + n) {
            got = (int)(r - WAIT_OBJECT_0);
            break;
        }
        /* A mutex whose owner ended without giving it back is this thread's now, as if it had. */
        if (r >= WAIT_ABANDONED_0 && r < WAIT_ABANDONED_0 + n) {
            got = (int)(r - WAIT_ABANDONED_0);
            break;
        }
        if (r == WAIT_FAILED) {
            got = NOT_ONE;
            break;
        }
#else
        struct timespec t;
        int ready;
#ifdef __linux__
        t = span_of(left);
        ready = ppoll(objects, (nfds_t)all, left == FOREVER ? NULL : &t, NULL);
#else
        cx_u64 ms = left / 1000000 + (left % 1000000 != 0);
        ready = poll(objects, (nfds_t)all, left == FOREVER ? -1 : ms > INT_MAX ? INT_MAX : (int)ms);
        (void)t;
#endif
        got = TIME_UP;
        for (cx_usize i = 0; i < n && got == TIME_UP; i++) {
            event* e = (event*)(uintptr_t)events[i];
            int on = ready > 0 ? objects[i].revents : 0;
            if (on & POLLNVAL) {
                got = NOT_ONE;
                continue;
            }
            /* Another thread may have taken it first. */
            if ((on || object_is_set(e)) && (e->kind != AUTO || object_take(e))) got = (int)i;
        }
        if (got != TIME_UP) break;
#endif
        if (left == 0) {
            got = TIME_UP;
            break;
        }
    }
    SLEEPER_LEAVES(me);
    /* Only now, since a library's panic goes on after this function, whose frame `me` is in. */
    if (got == NOT_ONE) cx_panic_text("std.sync", "one of the events waited for isn't one the system can wait for");
    return got;
}

/* --- locks ---------------------------------------------------------------------------------- */

/* A lock is a word: 0 when it's free, 1 when a thread has it, and 2 when others may wait for it. */
struct cx_sync_lock {
    cx_u32 word;
    cx_u32 owners;  /* the ends that reach it, a thread's having it among them */
    cx_usize owner; /* the thread that has it, as `cx_sync_here` gives it, or 0 */
    cx_u64 node;    /* its number in the check below */
#ifdef CX_SCHED
    cx_u32 run, id; /* the run that made it, and its number there */
#endif
};

cx_u64 cx_sync_serial(void) {
    static cx_u64 last;
    return __atomic_add_fetch(&last, 1, __ATOMIC_RELAXED);
}

/* A number for this thread that no other has, not even one that starts once this has ended, as may
 * have the same memory: a lock that a thread ended with isn't a later one's. */
cx_usize cx_sync_here(void) {
    static _Thread_local cx_usize here;
    if (!here) here = (cx_usize)cx_sync_serial();
    return here;
}

cx_u64 cx_sync_order_node(const cx_u8* name, cx_usize len, cx_bool task);
void cx_sync_order_forget(cx_u64 node);

cx_usize cx_sync_lock_new(const cx_u8* name, cx_usize len) {
    event_check();
    struct cx_sync_lock* l = (struct cx_sync_lock*)cx_alloc(sizeof *l);
    memset(l, 0, sizeof *l);
    l->owners = 1;
    l->node = cx_sync_order_node(name, len, 0);
    SCHED(if ((l->run = cx_sched_run_now())) l->id = cx_sched_object();)
    return (cx_usize)(uintptr_t)l;
}

void cx_sync_lock_share(cx_usize at) { __atomic_add_fetch(&((struct cx_sync_lock*)(uintptr_t)at)->owners, 1, __ATOMIC_RELAXED); }

void cx_sync_lock_drop(cx_usize at) {
    struct cx_sync_lock* l = (struct cx_sync_lock*)(uintptr_t)at;
    if (__atomic_sub_fetch(&l->owners, 1, __ATOMIC_ACQ_REL)) return;
    cx_sync_order_forget(l->node);
    cx_free(l, sizeof *l);
}

cx_u64 cx_sync_lock_node(cx_usize at) { return ((const struct cx_sync_lock*)(uintptr_t)at)->node; }

/* Takes the lock, or with `wait` 0 only if it's free. Gives 1 if it has it, 0 if it hasn't, 2 if this
 * thread has it already, which would wait for itself, and 3 if a thread of the static library has panicked
 * while another has it, which may be the one that panicked and never gives it back. With `wait` 2 no
 * thread panics with this lock, so it's waited for all the same. */
cx_u32 cx_sync_lock_take(cx_usize at, cx_u32 wait) {
    struct cx_sync_lock* l = (struct cx_sync_lock*)(uintptr_t)at;
    wait_check();
    if (__atomic_load_n(&l->owner, __ATOMIC_RELAXED) == cx_sync_here()) return 2;
    /* It's free by the time a check lets a thread that waits for it have it. */
    SCHED(if (l->run || cx_sched_run_now()) {
        run_check(l->run);
        if (!cx_sched_lock_take(&l->word, l->id, wait != 0)) return 0;
    })
    cx_u32 was = 0;
    if (!CX_PROBED(LOCKS, __atomic_compare_exchange_n(&l->word, &was, 1, 0, __ATOMIC_ACQUIRE, __ATOMIC_RELAXED))) {
        if (!wait) return 0;
        int left = 0;
        SLEEPER(me, &l->word);
        for (;;) {
            SLEEPER_LOOKS(me);
            if (!__atomic_exchange_n(&l->word, 2, __ATOMIC_ACQUIRE)) break;
            if (wait == 1 && (left = PANICKED())) break;
            word_sleep(&l->word, 2, FOREVER);
        }
        SLEEPER_LEAVES(me);
        if (left) return 3;
    }
    __atomic_store_n(&l->owner, cx_sync_here(), __ATOMIC_RELAXED);
    return 1;
}

void cx_sync_lock_give(cx_usize at) {
    struct cx_sync_lock* l = (struct cx_sync_lock*)(uintptr_t)at;
    SCHED(if (l->run || cx_sched_run_now()) {
        run_check(l->run);
        cx_sched_lock_give(l->id);
    })
    __atomic_store_n(&l->owner, 0, __ATOMIC_RELAXED);
    if (__atomic_exchange_n(&l->word, 0, __ATOMIC_RELEASE) == 2) word_wake(&l->word, 0);
}

/* --- the order of locks ----------------------------------------------------------------------
 * Two threads that take the same two locks in opposite orders can each end up waiting for the
 * other, and most runs don't show it. So a debug build keeps, for the whole process, each pair of
 * locks one was taken while the other was held, with the two places, and a thread that takes a lock
 * against that order is told before it waits, whether or not another thread is in the way this time.
 *
 * A worker of std.workers counts as a lock that's held for as long as it runs, and waiting for it
 * to end as taking that lock. So waiting for a worker while holding a lock the worker takes is a
 * cycle too, whichever of the two comes first.
 *
 * A pair is an edge of a graph, from what was held to what was taken, and a new edge from A to B is
 * refused when there's a way from B to A already. Release builds keep nothing of this. */

#ifdef CX_DEBUG
typedef struct {
    cx_u64 id;
    int task;
    char* name;
    const void* cell; /* the `Global` it stands for, if it does */
    cx_u64 turn;      /* how often that has been put back */
    cx_usize pairs;   /* how many edges it has, either way */
    /* Of the edges, and of the nodes, counted from 1, with 0 for none: */
    cx_usize first; /* the first edge from it */
    cx_usize by;    /* the edge that the last walk came to it by, and then, on the way found, left by */
    cx_usize then;  /* the node that walk looks at after it */
    cx_u64 walk;    /* the last walk that came to it */
} order_node;
typedef struct {
    cx_u64 from, to;
    cx_usize next;       /* the next edge from the same node, as `first` is */
    const char* from_at; /* where `from` was taken, empty for a worker */
    const char* to_at;   /* where `to` was taken, or waited for */
} order_edge;

static order_node* nodes;
static cx_usize nodes_len, nodes_cap;
static order_edge* edges;
static cx_usize edges_len, edges_cap;
/* Those that have ended, which stay in the lists until they're half of one: taking each out at once would
 * take as long as there are others. A node that has ended has no name. An edge between two of them may
 * count twice. */
static cx_usize nodes_gone, edges_gone;
static const char** places;
static cx_usize places_len, places_cap;
static cx_u64 node_last;

/* What this thread holds, the oldest first. One that holds more than this at once isn't checked
 * past them. */
#define HELD_MOST 32
typedef struct {
    cx_u64 id;
    cx_u64 turn; /* the node's, by which what another thread put back is known not to be held */
    const char* at;
} held_node;
static _Thread_local held_node held[HELD_MOST];
static _Thread_local cx_u32 held_len;
#ifdef CX_SCHED
static _Thread_local cx_u32 held_run; /* the run of a check's that's of, or 0 */
#endif
/* A check's threads go on to its next run, and one that was stopped with a lock hasn't got it any more. */
static void held_here(void) {
    SCHED(if (held_run != cx_sched_run_now()) {
        held_run = cx_sched_run_now();
        held_len = 0;
    })
}
static _Thread_local char why[2048];

/* Room for one more in a list of the check's own, which isn't counted as a leak of the program's. */
static void* order_room(void* list, cx_usize len, cx_usize* cap, cx_usize size) {
    if (len < *cap) return list;
    *cap = *cap ? *cap * 2 : 32;
    list = realloc(list, *cap * size);
    if (!list) cx_panic_capacity_held();
    return list;
}

static char* order_text(const cx_u8* text, cx_usize len) {
    char* s = (char*)malloc(len + 1);
    if (!s) cx_panic_capacity_held();
    memcpy(s, text, len);
    s[len] = 0;
    return s;
}

/* A place's text, kept once for the process: there are as many as calls in the program. */
static const char* order_place(const cx_u8* at, cx_usize len) {
    for (cx_usize i = 0; i < places_len; i++) {
        if (strlen(places[i]) == len && !memcmp(places[i], at, len)) return places[i];
    }
    places = (const char**)order_room(places, places_len, &places_cap, sizeof *places);
    return places[places_len++] = order_text(at, len);
}

/* The nodes are in the order of their numbers, as they were made. */
static order_node* order_find(cx_u64 id) {
    cx_usize a = 0, b = nodes_len;
    while (a < b) {
        cx_usize m = a + (b - a) / 2;
        if (nodes[m].id < id) a = m + 1;
        else b = m;
    }
    return a < nodes_len && nodes[a].id == id && nodes[a].name ? &nodes[a] : 0;
}

static int order_between(const order_node* from, cx_u64 to) {
    for (cx_usize i = from->first; i; i = edges[i - 1].next) {
        if (edges[i - 1].to == to) return 1;
    }
    return 0;
}

/* Adds edge `i` to its two nodes. */
static void order_link(cx_usize i) {
    order_node* from = order_find(edges[i].from);
    edges[i].next = from->first;
    from->first = i + 1;
    from->pairs++;
    order_find(edges[i].to)->pairs++;
}

/* The way from `from` to `to` with the fewest edges: how many it has, or 0 when there's none. Each node on
 * it, from the first, then has in `by` the edge it's left by. A walk comes to a node once, so it takes as
 * long as there are edges, however many ways there are. Every other thread's check waits for it. */
static cx_usize order_way(cx_u64 from, cx_u64 to) {
    static cx_u64 walks;
    order_node* last = order_find(from);
    if (!last) return 0;
    last->walk = ++walks;
    last->by = last->then = 0;
    for (cx_usize at = (cx_usize)(last - nodes) + 1; at; at = nodes[at - 1].then) {
        for (cx_usize i = nodes[at - 1].first; i; i = edges[i - 1].next) {
            order_node* n = order_find(edges[i - 1].to);
            if (!n || n->walk == walks) continue;
            n->walk = walks;
            n->by = i;
            n->then = 0;
            if (n->id == to) {
                cx_usize steps = 0;
                for (cx_usize by = i, before; by; by = before, steps++) {
                    order_node* b = order_find(edges[by - 1].from);
                    before = b->by;
                    b->by = by;
                }
                return steps;
            }
            last->then = (cx_usize)(n - nodes) + 1;
            last = n;
        }
    }
    return 0;
}

static void say(cx_usize* n, const char* a, const char* b, const char* c) {
    if (*n >= sizeof why) return;
    int k = snprintf(why + *n, sizeof why - *n, "%s%s%s", a, b, c);
    if (k > 0) *n += (cx_usize)k;
}

/* One edge in words, and whether it's the one that's being made now. */
static void say_edge(cx_usize* n, const order_edge* e, int now) {
    const order_node* from = order_find(e->from);
    const order_node* to = order_find(e->to);
    if (!from || !to) return;
    if (to->task) say(n, "worker `", to->name, now ? "` is waited for here" : "` was waited for at ");
    else say(n, "`", to->name, now ? "` is taken here" : "` was taken at ");
    if (!now) say(n, e->to_at, "", "");
    if (from->task) say(n, " by worker `", from->name, "`");
    else say(n, " with `", from->name, "` held since "), say(n, e->from_at, "", "");
}
#endif

cx_bool cx_sync_order_checked(void) {
#ifdef CX_DEBUG
    return 1;
#else
    return 0;
#endif
}

#ifdef CX_DEBUG
/* With own held. */
static cx_u64 order_add(const cx_u8* name, cx_usize len, int task, const void* cell) {
    nodes = (order_node*)order_room(nodes, nodes_len, &nodes_cap, sizeof *nodes);
    nodes[nodes_len++] = (order_node){.id = ++node_last, .task = task, .name = order_text(name, len), .cell = cell};
    return node_last;
}
#endif

/* A number for a lock or a worker in the check. 0 in a release build. */
cx_u64 cx_sync_order_node(const cx_u8* name, cx_usize len, cx_bool task) {
#ifdef CX_DEBUG
    own_take();
    cx_u64 id = order_add(name, len, task, 0);
    own_give();
    return id;
#else
    (void)name, (void)len, (void)task;
    return 0;
#endif
}

#ifdef CX_DEBUG
/* Takes those that have ended out of the lists. */
static void order_sweep(void) {
    cx_usize k = 0;
    for (cx_usize i = 0; i < edges_len; i++) {
        if (order_find(edges[i].from) && order_find(edges[i].to)) edges[k++] = edges[i];
    }
    edges_len = k;
    k = 0;
    for (cx_usize i = 0; i < nodes_len; i++) {
        if (!nodes[i].name) continue;
        nodes[k] = nodes[i];
        nodes[k].first = nodes[k].pairs = 0;
        k++;
    }
    nodes_len = k;
    for (cx_usize i = 0; i < edges_len; i++) order_link(i);
    nodes_gone = edges_gone = 0;
}
#endif

/* One that has ended, with every pair it was in. */
void cx_sync_order_forget(cx_u64 node) {
#ifdef CX_DEBUG
    own_take();
    order_node* it = order_find(node);
    if (it) {
        edges_gone += it->pairs;
        nodes_gone++;
        free(it->name);
        it->name = 0;
        if (nodes_gone * 2 > nodes_len || edges_gone * 2 > edges_len) order_sweep();
    }
    own_give();
#else
    (void)node;
#endif
}

/* Before `node` is taken or waited for at `at`: how long the message is that says why it can't be,
 * or 0. A pair that's new is kept. */
cx_usize cx_sync_order_before(cx_u64 node, const cx_u8* at, cx_usize len) {
#ifdef CX_DEBUG
    held_here();
    if (!held_len) return 0;
    cx_usize n = 0;
    own_take();
    int has_it = 0;
    cx_u32 kept = 0;
    for (cx_u32 i = 0; i < held_len; i++) {
        const order_node* it = order_find(held[i].id);
        if (!it || it->turn != held[i].turn) continue;
        has_it |= held[i].id == node;
        held[kept++] = held[i];
    }
    held_len = kept;
    const char* here_at = order_place(at, len);
    /* A thread that has it already is told so, and doesn't wait. */
    for (cx_u32 i = 0; i < held_len && !n && !has_it; i++) {
        const order_node* from = order_find(held[i].id);
        if (order_between(from, node) || !order_find(node)) continue;
        order_edge e = {.from = held[i].id, .to = node, .from_at = held[i].at, .to_at = here_at};
        cx_usize steps = order_way(node, held[i].id);
        if (steps) {
            say_edge(&n, &e, 1);
            say(&n, ", but ", "", "");
            cx_u64 at_node = node;
            for (cx_usize k = 0; k < steps; k++) {
                const order_edge* on = &edges[order_find(at_node)->by - 1];
                at_node = on->to;
                cx_usize was = n;
                if (k) say(&n, ", and ", "", "");
                say_edge(&n, on, 0);
                if (!k || n + 100 < sizeof why) continue;
                /* There's no room for all of a long way. */
                char more[64];
                snprintf(more, sizeof more, ", and so on for %llu more", (unsigned long long)(steps - k));
                n = was;
                say(&n, more, "", "");
                break;
            }
            say(&n, ": each could wait for the other for ever", "", "");
            break;
        }
        edges = (order_edge*)order_room(edges, edges_len, &edges_cap, sizeof *edges);
        edges[edges_len] = e;
        order_link(edges_len++);
    }
    own_give();
    return n < sizeof why ? n : sizeof why - 1;
#else
    (void)node, (void)at, (void)len;
    return 0;
#endif
}

const cx_u8* cx_sync_order_why(void) {
#ifdef CX_DEBUG
    return (const cx_u8*)why;
#else
    return (const cx_u8*)"";
#endif
}

/* Once this thread has `node`, and once it has given it back. */
void cx_sync_order_held(cx_u64 node, const cx_u8* at, cx_usize len) {
#ifdef CX_DEBUG
    held_here();
    if (held_len == HELD_MOST) return;
    own_take();
    const char* p = order_place(at, len);
    const order_node* it = order_find(node);
    cx_u64 turn = it ? it->turn : 0;
    own_give();
    held[held_len++] = (held_node){node, turn, p};
#else
    (void)node, (void)at, (void)len;
#endif
}

void cx_sync_order_given(cx_u64 node) {
#ifdef CX_DEBUG
    held_here();
    for (cx_u32 i = held_len; i-- > 0;) {
        if (held[i].id != node) continue;
        memmove(&held[i], &held[i + 1], (held_len - i - 1) * sizeof held[0]);
        held_len--;
        return;
    }
#else
    (void)node;
#endif
}

/* A `Global`'s cell is a lock that's held from `take` to `put`. They're checked only in a program
 * that asks for it, since one that has always taken two of them in either order would panic. */
#ifdef CX_DEBUG
extern void (*cx_global_order)(const void* cell, const char* name, const char* at, int step);

/* Takes out of a type's name in C the `_` and 16 digits that tell it from another of the same name. */
static void plain_name(char* s) {
    char* to = s;
    while (*s) {
        size_t n = *s == '_' ? strspn(s + 1, "0123456789abcdef") : 0;
        if (n == 16) s += 17;
        else *to++ = *s++;
    }
    *to = 0;
}

static void global_order(const void* cell, const char* name, const char* at, int step) {
    own_take();
    cx_u64 id = 0;
    for (cx_usize i = 0; i < nodes_len && !id; i++) {
        if (nodes[i].cell == cell) id = nodes[i].id;
    }
    /* Whichever thread took it hasn't got it any more. */
    if (id && step == 2) order_find(id)->turn++;
    if (!id && step != 2) {
        /* The cell's key is the type's name in C, `std_memory__Global_World` for a `Global<World>`. */
        static const char prefix[] = "std_memory__Global_";
        char text[256];
        if (!strncmp(name, prefix, sizeof prefix - 1)) snprintf(text, sizeof text, "Global<%s>", name + sizeof prefix - 1);
        else snprintf(text, sizeof text, "%s", name);
        plain_name(text);
        id = order_add((const cx_u8*)text, strlen(text), 0, cell);
    }
    own_give();
    if (step == 0 && cx_sync_order_before(id, (const cx_u8*)at, strlen(at))) cx_panic_text(at, why);
    if (step == 1) cx_sync_order_held(id, (const cx_u8*)at, strlen(at));
    if (step == 2 && id) cx_sync_order_given(id);
}
#endif

void cx_sync_order_globals(void) {
#ifdef CX_DEBUG
    __atomic_store_n(&cx_global_order, global_order, __ATOMIC_RELEASE);
#endif
}
