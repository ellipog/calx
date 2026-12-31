/* std.thread: the threads a program's core runs its services on, and the queues they talk to the
 * rest through (D49, D121). Linked only into programs that use them.
 *
 * A queue is a ring of messages, each `size` bytes, moved in and out by copying their bytes: a
 * Calx value has one owner, so a message the queue holds is the queue's until a receiver takes
 * it. A lock guards the ring, with a condition a waiting receiver sleeps on. The queue counts its
 * ends, and the last one to go frees it, with any messages still in it. Once every receiver has
 * gone, nothing could take a message, so the queue drops those it holds and every one sent
 * after; once every sender has gone, `wait` gives `none` when the ring is empty, which is how a
 * service's loop ends.
 *
 * std.memory's `Global<T>` cells are here too, since they lock as a queue does. */

#include "calx_rt.h"

#include <stdlib.h>
#include <string.h>

#ifdef _WIN32
#if defined(__x86_64__) || defined(_M_X64)
#include "calx_win32_min.h"
#else
#define WIN32_LEAN_AND_MEAN
#include <windows.h>
#endif
#else
#include <pthread.h>
#include <time.h>
#include <unistd.h>
#endif
#include "calx_probe.h"

int cx_in_parallel(void);
CX_COLD void cx_panic_text(const char* at, const char* message);
void cx_service_started(void);
#ifdef _WIN32
int cx_os_thread(HANDLE* thread, LPTHREAD_START_ROUTINE run, void* arg);
#else
int cx_os_thread(pthread_t* thread, void* (*run)(void*), void* arg);
#endif
void cx_service_enter(void);
void cx_service_leave(void);
void cx_thread_name_spawned(cx_u64 n);
#ifdef CX_STATICLIB
/* In calx_rt.c, for a static library (CLX-407). */
cx_u32 cx_staticlib_run_now(void);
void cx_staticlib_thread(void (*run)(void*), void* task, cx_u32 run_of);
int cx_staticlib_told(void);
extern void (*cx_staticlib_wake)(void);
#endif
#ifdef CX_DEBUG
/* In calx_rt.c: a check of the order `Global`s are taken in, which a program may ask for. */
extern void (*cx_global_order)(const void* cell, const char* name, const char* at, int step);
static void g_order(const cx_global* g, const char* at, int step);
#define G_ORDER(g, at, step) \
    do { \
        if (!SCHED_MINE()) g_order(g, at, step); \
    } while (0)
#else
#define G_ORDER(g, at, step) ((void)0)
#endif

/* How many messages a queue has room for at first. */
#define RING_FIRST 16
/* In a program that uses std.schedule, calx_sched.c holds this file, and what a thread of a check's
 * does here is a step that's chosen first. It gives `SCHED` its meaning then. */
#ifdef CX_SCHED
#define SCHED(x) x
#define SCHED_MINE() sched_mine()
#else
#define SCHED(x)
#define SCHED_MINE() 0
#endif

struct cx_queue {
#ifdef _WIN32
    SRWLOCK lock;
    CONDITION_VARIABLE ready;
#else
    pthread_mutex_t lock;
    pthread_cond_t ready;
#endif
    unsigned char* ring;
    cx_usize cap, head, len; /* in messages */
    cx_usize size;           /* each message's bytes */
    void (*drop)(void*);     /* frees what a message owns, or null when it owns nothing */
    cx_usize senders, receivers, waiting;
    SCHED(cx_u32 run; cx_u32 id; cx_u32 sent; cx_u32 took;)
};

/* How long a thread waits on an empty queue before it counts as idle and gives back the memory it
 * keeps for itself, in calx_alloc.c (CLX-117). */
#define IDLE_NS 2000000000ull
void cx_alloc_idle(void);
int cx_alloc_idle_step(void);

/* A host callback is still inside the call, even when allocating outside its heap. */
int cx_in_plugin(void);
int cx_ph_mine(const void* p);

#ifdef _WIN32
static void q_lock(cx_queue* q) {
    AcquireSRWLockExclusive(&q->lock);
    CX_CRIT_ENTER();
}
static void q_unlock(cx_queue* q) {
    CX_CRIT_LEAVE();
    ReleaseSRWLockExclusive(&q->lock);
}
static void q_wait(cx_queue* q) { SleepConditionVariableSRW(&q->ready, &q->lock, INFINITE, 0); }
/* Waits until woken, or `ms` has gone by. */
static void q_wait_ms(cx_queue* q, cx_u64 ms) {
    SleepConditionVariableSRW(&q->ready, &q->lock, ms >= INFINITE ? INFINITE - 1 : (DWORD)ms, 0);
}
static void q_wake_one(cx_queue* q) { WakeConditionVariable(&q->ready); }
static void q_wake_all(cx_queue* q) { WakeAllConditionVariable(&q->ready); }
/* Nanoseconds on a clock that only goes forward. */
static cx_u64 now_ns(void) {
    static LARGE_INTEGER hz;
    if (!hz.QuadPart) QueryPerformanceFrequency(&hz);
    LARGE_INTEGER t;
    QueryPerformanceCounter(&t);
    cx_u64 f = (cx_u64)hz.QuadPart, c = (cx_u64)t.QuadPart;
    return c / f * 1000000000ull + c % f * 1000000000ull / f;
}
#else
static void q_lock(cx_queue* q) {
    pthread_mutex_lock(&q->lock);
    CX_CRIT_ENTER();
}
static void q_unlock(cx_queue* q) {
    CX_CRIT_LEAVE();
    pthread_mutex_unlock(&q->lock);
}
static void q_wait(cx_queue* q) { pthread_cond_wait(&q->ready, &q->lock); }
static void q_wait_ms(cx_queue* q, cx_u64 ms) {
    struct timespec t;
    clock_gettime(CLOCK_REALTIME, &t);
    t.tv_sec += (time_t)(ms / 1000);
    t.tv_nsec += (long)(ms % 1000) * 1000000L;
    if (t.tv_nsec >= 1000000000L) {
        t.tv_sec += 1;
        t.tv_nsec -= 1000000000L;
    }
    pthread_cond_timedwait(&q->ready, &q->lock, &t);
}
static void q_wake_one(cx_queue* q) { pthread_cond_signal(&q->ready); }
static void q_wake_all(cx_queue* q) { pthread_cond_broadcast(&q->ready); }
static cx_u64 now_ns(void) {
    struct timespec t;
    clock_gettime(CLOCK_MONOTONIC, &t);
    return (cx_u64)t.tv_sec * 1000000000ull + (cx_u64)t.tv_nsec;
}
#endif

/* Waits, with `q` locked, while it's empty and some sender is left, or, with `limit`, until the
 * clock passes it. A thread whose wait goes on IDLE_NS is idle: it gives back what memory it keeps,
 * without the queue's lock, a step at a time while the queue stays empty, then waits on. A timed
 * wait is woken early, as a condition's can be, so it's counted again from the clock each time
 * round. */
#ifdef CX_STATICLIB
/* A static library's thread stops waiting once the library has stopped, and gets `none`. */
#define Q_TOLD() cx_staticlib_told()
#else
#define Q_TOLD() 0
#endif

static void q_wait_until(cx_queue* q, int limited, cx_u64 limit) {
    cx_u64 idle_at = 0;
    int idle = 0;
    int more = 0;
    while (!q->len && q->senders && !Q_TOLD()) {
        cx_u64 now = now_ns();
        if (!idle_at) idle_at = now + IDLE_NS;
        if (limited && now >= limit) return;
        if (!idle && now >= idle_at) {
            idle = more = 1;
            q_unlock(q);
            cx_alloc_idle();
            q_lock(q);
            continue;
        }
        if (more) {
            q_unlock(q);
            more = cx_alloc_idle_step();
            q_lock(q);
            continue;
        }
        q->waiting++;
        if (idle && !limited) {
            q_wait(q);
        } else {
            cx_u64 until = idle || (limited && limit < idle_at) ? limit : idle_at;
            /* Rounded up to milliseconds, so it's never woken before its time by the rounding. */
            q_wait_ms(q, (until - now + 999999) / 1000000);
        }
        q->waiting--;
    }
}

/* A plugin's call uses only queues it made, in its heap: a message sent to one made outside would
 * hold blocks its heap's reset frees, one taken from it blocks of the program's that a panic would
 * leak, and an end made of it a count of the program's queue that a panic would never give back
 * (CLX-74). */
static int q_external(const cx_queue* q) {
    return __builtin_expect(cx_in_plugin(), 0) && !cx_ph_mine(q);
}

static void q_mine(const cx_queue* q, const char* at) {
    if (q_external(q)) {
        cx_panic_text(at, "a plugin's call can't use a queue made outside it, whose messages would outlive its heap; "
                          "give back what it would send");
    }
}

/* Which message came first would depend on the threads, one thread or many, so it's the same
 * panic either way. */
static void q_check(const cx_queue* q, const char* at) {
    if (cx_in_parallel()) {
        cx_panic_text(at, "a queue can't be used inside a `parallel for`, since the order of the iterations' "
                          "messages would depend on timing");
    }
    q_mine(q, at);
}

static unsigned char* slot(cx_queue* q, cx_usize i) {
    cx_usize at = q->head + i;
    if (at >= q->cap) at -= q->cap;
    return q->ring + at * q->size;
}

/* Drops the messages in a ring taken from its queue, and frees it. It's outside the lock, since a
 * message can hold an end of the same queue, whose drop takes the lock. */
static void drop_ring(unsigned char* ring, cx_usize cap, cx_usize head, cx_usize len, cx_usize size, void (*drop)(void*)) {
    if (drop) {
        for (cx_usize i = 0, at = head; i < len; i++, at = at + 1 == cap ? 0 : at + 1) drop(ring + at * size);
    }
    if (cap) cx_free(ring, cap * size);
}

/* Frees a queue that no end reaches, so nothing else can hold its lock. */
static void q_free(cx_queue* q) {
    drop_ring(q->ring, q->cap, q->head, q->len, q->size, q->drop);
#ifndef _WIN32
    pthread_mutex_destroy(&q->lock);
    pthread_cond_destroy(&q->ready);
#endif
    cx_free(q, sizeof *q);
}

cx_Receiver cx_queue_new(cx_usize size, void (*drop)(void*)) {
    cx_queue* q = (cx_queue*)cx_alloc(sizeof *q);
    memset(q, 0, sizeof *q);
#ifdef _WIN32
    InitializeSRWLock(&q->lock);
    InitializeConditionVariable(&q->ready);
#else
    pthread_mutex_init(&q->lock, NULL);
    pthread_cond_init(&q->ready, NULL);
#endif
    q->size = size ? size : 1;
    q->drop = drop;
    q->receivers = 1;
    SCHED(q->run = sched_run_now(); if (q->run) q->id = sched_object();)
    return (cx_Receiver){q};
}

cx_Sender cx_queue_sender(const cx_Receiver* r) {
    cx_queue* q = r->q;
    q_mine(q, "std.thread");
    SCHED(sched_queue(q, ST_OPEN, 0, "");)
    q_lock(q);
    q->senders++;
    q_unlock(q);
    return (cx_Sender){q};
}

cx_Sender cx_queue_share_sender(const cx_Sender* s) {
    cx_queue* q = s->q;
    if (q_external(q)) {
        cx_panic_text("std.thread", "a plugin's call can't share a sender for a queue made outside it. "
                                    "Copying a value that holds a sender shares it too. Return the data for the host to send");
    }
    q_lock(q);
    q->senders++;
    q_unlock(q);
    return (cx_Sender){q};
}

cx_Receiver cx_queue_share_receiver(const cx_Receiver* r) {
    cx_queue* q = r->q;
    q_mine(q, "std.thread");
    q_lock(q);
    q->receivers++;
    q_unlock(q);
    return (cx_Receiver){q};
}

void cx_queue_send(const cx_Sender* s, void* message, const char* at) {
    q_check(s->q, at);
    cx_queue* q = s->q;
    SCHED(sched_queue(q, ST_SEND, 0, at); sched_sent(q);)
    q_lock(q);
    if (!q->receivers) {
        /* Nothing can ever take it. */
        q_unlock(q);
        if (q->drop) q->drop(message);
        return;
    }
    if (q->len == q->cap) {
        cx_usize cap = q->cap ? q->cap * 2 : RING_FIRST;
        unsigned char* ring = (unsigned char*)cx_alloc(cap * q->size);
        for (cx_usize i = 0; i < q->len; i++) memcpy(ring + i * q->size, slot(q, i), q->size);
        if (q->cap) cx_free(q->ring, q->cap * q->size);
        q->ring = ring;
        q->cap = cap;
        q->head = 0;
    }
    memcpy(slot(q, q->len), message, q->size);
    q->len++;
    if (q->waiting) q_wake_one(q);
    q_unlock(q);
}

/* A ring of more bytes than this doesn't outlive the burst it grew for, unless it's one as it began. */
#define RING_KEPT ((cx_usize)256 << 10)

/* Takes the first message into `out`, under the lock. Gives the ring, to be freed with
 * `free_ring` once the lock's given back, when that was the last message of a large one, or else a
 * queue would hold the memory of its largest burst for good (CLX-916). */
static unsigned char* take(cx_queue* q, void* out, cx_usize* bytes) {
    memcpy(out, q->ring + q->head * q->size, q->size);
    q->head = q->head + 1 == q->cap ? 0 : q->head + 1;
    q->len--;
    if (q->len || q->cap <= RING_FIRST || q->cap * q->size <= RING_KEPT) return 0;
    unsigned char* ring = q->ring;
    *bytes = q->cap * q->size;
    q->ring = 0;
    q->cap = q->head = 0;
    return ring;
}

static void free_ring(unsigned char* ring, cx_usize bytes) {
    if (ring) cx_free(ring, bytes);
}

cx_bool cx_queue_next(const cx_Receiver* r, void* out, const char* at) {
    q_check(r->q, at);
    cx_queue* q = r->q;
    SCHED(sched_queue(q, ST_NEXT, 0, at);)
    q_lock(q);
    cx_bool got = q->len != 0;
    cx_usize bytes = 0;
    unsigned char* ring = got ? take(q, out, &bytes) : 0;
    q_unlock(q);
    free_ring(ring, bytes);
    SCHED(if (!got) sched_yields(); else sched_took(q); sched_got(got);)
    return got;
}

#ifdef CX_STATICLIB
/* The threads of a static library waiting on a queue now, so that each can be woken when the
 * library stops, to see that it has (CLX-407). A thread joins the list before it takes the
 * queue's lock, and leaves it after it gives that back, and the waking takes the list's lock and
 * then each queue's, never the other way round. The library's stopping is stored before the
 * waking looks for waiters, and a waiter looks at it under the queue's lock after it has joined,
 * so either the waiter sees it or the waking finds the waiter. */
typedef struct q_waiter {
    cx_queue* q;
    struct q_waiter* prev;
    struct q_waiter* next;
} q_waiter;

static q_waiter* waiters;
#ifdef _WIN32
static SRWLOCK waiters_lock = SRWLOCK_INIT;
static void waiters_take(void) { AcquireSRWLockExclusive(&waiters_lock); }
static void waiters_give(void) { ReleaseSRWLockExclusive(&waiters_lock); }
#else
static pthread_mutex_t waiters_lock = PTHREAD_MUTEX_INITIALIZER;
/* The process the waiters are in, or 0 before the first. In one a host forked, the threads that waited
 * aren't there, and new threads get their stacks, which the list is on. */
static pid_t waiters_pid;
static void waiters_take(void) {
    pthread_mutex_lock(&waiters_lock);
    pid_t me = getpid();
    if (waiters_pid == me) return;
    waiters = 0;
    waiters_pid = me;
}
static void waiters_give(void) { pthread_mutex_unlock(&waiters_lock); }
#endif

/* Wakes the threads waiting on a queue and those waiting for a `Global`'s value, which is what
 * `cx_staticlib_wake` is once either has been used. */
static void wake_all(void);

static void q_wake_waiters(void) {
    waiters_take();
    for (q_waiter* w = waiters; w; w = w->next) {
        q_lock(w->q);
        q_wake_all(w->q);
        q_unlock(w->q);
    }
    waiters_give();
}

static void q_waiting(q_waiter* w, cx_queue* q) {
    w->q = q;
    w->prev = 0;
    waiters_take();
    w->next = waiters;
    if (waiters) waiters->prev = w;
    waiters = w;
    waiters_give();
    if (__atomic_load_n(&cx_staticlib_wake, __ATOMIC_SEQ_CST) != wake_all) __atomic_store_n(&cx_staticlib_wake, wake_all, __ATOMIC_SEQ_CST);
}

static void q_waited(q_waiter* w) {
    waiters_take();
    if (w->prev) w->prev->next = w->next;
    else waiters = w->next;
    if (w->next) w->next->prev = w->prev;
    waiters_give();
}
#endif

cx_bool cx_queue_wait(const cx_Receiver* r, void* out, const char* at) {
    q_check(r->q, at);
    cx_queue* q = r->q;
    SCHED(sched_queue(q, ST_WAIT, 0, at);)
#ifdef CX_STATICLIB
    q_waiter me;
    q_waiting(&me, q);
#endif
    q_lock(q);
    q_wait_until(q, 0, 0);
    cx_bool got = q->len != 0;
    cx_usize bytes = 0;
    unsigned char* ring = got ? take(q, out, &bytes) : 0;
    q_unlock(q);
    free_ring(ring, bytes);
    SCHED(if (got) sched_took(q); sched_got(got);)
#ifdef CX_STATICLIB
    q_waited(&me);
#endif
    return got;
}

/* As `cx_queue_wait`, but for at most `ns`: no message then is none, as a closed queue's is. */
cx_bool cx_queue_wait_for(const cx_Receiver* r, void* out, cx_u64 ns, const char* at) {
    q_check(r->q, at);
    cx_queue* q = r->q;
    SCHED(sched_queue(q, ST_WAIT_FOR, ns, at);)
#ifdef CX_STATICLIB
    q_waiter me;
    q_waiting(&me, q);
#endif
    q_lock(q);
    if (!q->len && q->senders && SCHED_MINE()) {
        /* Nothing has come, and its turn has: the time is up. */
        SCHED(sched_wait_ended(ns);)
    } else if (!q->len && q->senders && ns) {
        cx_u64 now = now_ns();
        /* So far off it can't come, it's the same as no limit. */
        cx_u64 limit = now + ns;
        q_wait_until(q, limit > now, limit);
    }
    cx_bool got = q->len != 0;
    cx_usize bytes = 0;
    unsigned char* ring = got ? take(q, out, &bytes) : 0;
    q_unlock(q);
    free_ring(ring, bytes);
    SCHED(if (got) sched_took(q); sched_got(got);)
#ifdef CX_STATICLIB
    q_waited(&me);
#endif
    return got;
}

/* A moved-out end is zero, and dropping it does nothing. */
void cx_drop_Sender(cx_Sender* s) {
    cx_queue* q = s->q;
    if (!q) return;
    SCHED(sched_queue(q, ST_CLOSE_S, 0, "");)
    q_lock(q);
    q->senders--;
    int last = !q->senders && !q->receivers;
    /* A receiver waiting for a message now knows none can come. */
    if (!q->senders && q->waiting) q_wake_all(q);
    q_unlock(q);
    if (last) q_free(q);
}

void cx_drop_Receiver(cx_Receiver* r) {
    cx_queue* q = r->q;
    if (!q) return;
    SCHED(sched_queue(q, ST_CLOSE_R, 0, "");)
    q_lock(q);
    q->receivers--;
    if (q->receivers) {
        q_unlock(q);
        return;
    }
    /* Nothing can take the messages left, so they go now, and every one sent from now on when
     * it's sent. A sender that's left may be in one of them, and the last sender to go frees the
     * queue then; with none left, nothing reaches the queue but this. */
    int last = !q->senders;
    unsigned char* ring = q->ring;
    cx_usize cap = q->cap, head = q->head, len = q->len, size = q->size;
    void (*drop)(void*) = q->drop;
    q->ring = 0;
    q->cap = q->head = q->len = 0;
    q_unlock(q);
    drop_ring(ring, cap, head, len, size, drop);
    if (last) q_free(q);
}

/* --- std.memory's `Global<T>` (CLX-738) -----------------------------------------------------
 * One cell for each type a binary names in a `Global<T>`, made the first time a function of
 * that type's is called and kept until the process ends. A cell holds a value, holds none, or
 * has lent its value to a thread, which puts it back. While it's lent, another thread's `take`
 * waits for it, so the value is only ever reached from one thread at a time, as a lock's is, and
 * the lending thread's own `take` gets none at once, so a callback that comes back into the
 * library while its caller has the value doesn't wait on itself. The cells, their names and their
 * room come from the system's allocator, never Calx's, since they outlive every leak check.
 *
 * A cell is found by its binary and its name: the program and each library it opens (D123) have
 * cells of their own, since a type in one is never the same as a type of the same name in the
 * other. The binary is the address of `cx_global_cell` as the code calling it sees it: in a
 * program, the function, and in a library, its own pointer to it. A library's cells are emptied
 * and given up as it's closed. */

enum { G_EMPTY, G_FULL, G_LENT };

struct cx_global {
#ifdef _WIN32
    SRWLOCK lock;
    CONDITION_VARIABLE back;
#else
    pthread_mutex_t lock;
    pthread_cond_t back; /* the value has been put back */
#endif
    struct cx_global* next;
    const void* binary;
    const char* key;
    cx_usize size;
    void (*drop)(void*); /* frees what a value owns, or null when it owns nothing */
    unsigned char* value; /* only ever copied in and out, so it needn't be aligned */
    const void* lent_to;  /* the thread holding the value when it's lent */
    cx_usize waiting;
    int state;
    SCHED(cx_u32 id;)
};

/* Its address names this thread. */
static _Thread_local char g_me;

/* The cells, newest first. A cell is added at the head, with its `next` set first, and never
 * freed, so what's after the head is read without the lock. Its lock comes before a cell's. */
static cx_global* g_cells;
#ifdef _WIN32
static SRWLOCK cells_lock = SRWLOCK_INIT;
static void cells_take(void) { AcquireSRWLockExclusive(&cells_lock); }
static void cells_give(void) { ReleaseSRWLockExclusive(&cells_lock); }
static void g_lock(cx_global* g) {
    AcquireSRWLockExclusive(&g->lock);
    CX_CRIT_ENTER();
}
static void g_unlock(cx_global* g) {
    CX_CRIT_LEAVE();
    ReleaseSRWLockExclusive(&g->lock);
}
static void g_wait(cx_global* g) { SleepConditionVariableSRW(&g->back, &g->lock, INFINITE, 0); }
static void g_wake(cx_global* g) { WakeAllConditionVariable(&g->back); }
#else
static pthread_mutex_t cells_lock = PTHREAD_MUTEX_INITIALIZER;
static void cells_take(void) { pthread_mutex_lock(&cells_lock); }
static void cells_give(void) { pthread_mutex_unlock(&cells_lock); }
static void g_lock(cx_global* g) {
    pthread_mutex_lock(&g->lock);
    CX_CRIT_ENTER();
}
static void g_unlock(cx_global* g) {
    CX_CRIT_LEAVE();
    pthread_mutex_unlock(&g->lock);
}
static void g_wait(cx_global* g) { pthread_cond_wait(&g->back, &g->lock); }
static void g_wake(cx_global* g) { pthread_cond_broadcast(&g->back); }
#endif

#ifdef CX_DEBUG
static void g_order(const cx_global* g, const char* at, int step) {
    void (*order)(const void*, const char*, const char*, int) = __atomic_load_n(&cx_global_order, __ATOMIC_ACQUIRE);
    if (order) order(g, g->key, at, step);
}
#endif

/* In calx_rt.c, which calls it as the program, a test or a static library's run ends. */
extern void (*cx_globals_end)(void);

/* Empties the cells of `binary`, or every cell for null, dropping their values, and says whether
 * one held a value. A value lent out is its thread's to drop, which, in a static library, has
 * been told the library stopped, so its `put` drops it. A `@handle` type's `drop` runs the
 * program's code, which can use a `Global` too, so a value is dropped holding no lock, from a copy
 * of its own. */
static int globals_drop(const void* binary) {
    cells_take();
    cx_global* first = g_cells;
    cells_give();
    int held = 0;
    for (cx_global* g = first; g; g = g->next) {
        void* dead = 0;
        void (*drop)(void*) = 0;
        g_lock(g);
        if (binary && g->binary != binary) {
            g_unlock(g);
            continue;
        }
        if (g->state == G_FULL) {
            held = 1;
            drop = g->drop;
            /* Without the room, the value is left to the system as the process ends. */
            if (drop) dead = malloc(g->size ? g->size : 1);
            if (dead) memcpy(dead, g->value, g->size);
        }
        g->state = G_EMPTY;
        g->lent_to = 0;
        G_ORDER(g, "", 2);
        if (g->waiting) g_wake(g);
        g_unlock(g);
        if (dead) {
            drop(dead);
            free(dead);
        }
    }
    return held;
}

/* The program, a test or a static library's run has ended: each cell's value is dropped, and the
 * cells are gone over again until none holds a value, for one a `drop` put. */
static void globals_end(void) {
    while (globals_drop(0)) {
    }
}

/* The libraries the program has open (D123), by the `binary` that names their cells, and how many
 * times each is open, as the system counts them. Under the cells' lock. */
typedef struct g_library {
    const void* binary;
    cx_usize opens;
    struct g_library* next;
} g_library;
static g_library* g_libraries;

void cx_globals_opened(const void* binary) {
    cells_take();
    g_library* l = g_libraries;
    while (l && l->binary != binary) l = l->next;
    if (!l) {
        l = (g_library*)malloc(sizeof *l);
        if (!l) {
            cells_give();
            cx_panic_capacity();
        }
        l->binary = binary;
        l->opens = 0;
        l->next = g_libraries;
        g_libraries = l;
    }
    l->opens++;
    cells_give();
}

/* As the library's last open is closed, before the system unloads it: its values are dropped by
 * its own code, and its cells are never found again, so a `drop` the cell keeps is never called
 * once that code is gone, and a library loaded again, at the same address or not, starts with
 * cells of its own. */
void cx_globals_closed(const void* binary) {
    cells_take();
    g_library** at = &g_libraries;
    while (*at && (*at)->binary != binary) at = &(*at)->next;
    g_library* l = *at;
    int last = l && --l->opens == 0;
    if (last) *at = l->next;
    cells_give();
    if (!last) return;
    free(l);
    while (globals_drop(binary)) {
    }
    cells_take();
    for (cx_global* g = g_cells; g; g = g->next) {
        g_lock(g);
        if (g->binary == binary) g->binary = 0;
        g_unlock(g);
    }
    cells_give();
}

#ifdef CX_STATICLIB
/* Wakes every thread waiting for a cell's value, so a thread of a run that has stopped sees it has,
 * as `q_wake_waiters` does for a queue's. */
static void g_wake_waiters(void) {
    cells_take();
    for (cx_global* g = g_cells; g; g = g->next) {
        g_lock(g);
        if (g->waiting) g_wake(g);
        g_unlock(g);
    }
    cells_give();
}

static void wake_all(void) {
    q_wake_waiters();
    g_wake_waiters();
}
#define G_TOLD() cx_staticlib_told()
#else
#define G_TOLD() 0
#endif

/* Which iteration had the value first would depend on the threads, and an iteration on the
 * thread that has it lent would get none where one on another would wait for it, so it's a
 * panic, as a queue's is. A plugin's call can't keep a value past its heap's reset. */
static void g_check(const char* at) {
    if (cx_in_parallel()) {
        cx_panic_text(at, "a `Global` can't be used inside a `parallel for`, since which iteration had its value first "
                          "would depend on timing");
    }
    if (__builtin_expect(cx_in_plugin(), 0)) {
        cx_panic_text(at, "a plugin's call can't use a `Global`, whose value would outlive its heap");
    }
}

cx_global* cx_global_cell(const void* binary, const char* key, cx_usize size, void (*drop)(void*)) {
    cells_take();
    cx_global* g = g_cells;
    while (g && !(g->binary == binary && strcmp(g->key, key) == 0)) g = g->next;
    if (!g) {
        /* The cell, its name and the room for its value. */
        cx_usize name = strlen(key) + 1;
        unsigned char* m = (unsigned char*)malloc(sizeof *g + name + (size ? size : 1));
        if (!m) {
            cells_give();
            cx_panic_capacity();
        }
        g = (cx_global*)m;
        memset(g, 0, sizeof *g);
#ifdef _WIN32
        InitializeSRWLock(&g->lock);
        InitializeConditionVariable(&g->back);
#else
        pthread_mutex_init(&g->lock, NULL);
        pthread_cond_init(&g->back, NULL);
#endif
        char* k = (char*)(m + sizeof *g);
        memcpy(k, key, name);
        g->binary = binary;
        g->key = k;
        g->size = size;
        g->drop = drop;
        g->value = (unsigned char*)k + name;
        g->state = G_EMPTY;
        g->next = g_cells;
        if (!g_cells) __atomic_store_n(&cx_globals_end, globals_end, __ATOMIC_RELEASE);
        g_cells = g;
    }
    cells_give();
    if (g->size != size) {
        cx_panic_text("std.memory", "a `Global`'s type has another size than when its cell was made; build every "
                                    "part of the program with the same compiler");
    }
#ifdef CX_STATICLIB
    /* Before any thread can wait on the cell: the library's stopping either finds the waiter or
     * is seen by it, as for a queue's. */
    if (__atomic_load_n(&cx_staticlib_wake, __ATOMIC_SEQ_CST) != wake_all) {
        __atomic_store_n(&cx_staticlib_wake, wake_all, __ATOMIC_SEQ_CST);
    }
#endif
    return g;
}

cx_bool cx_global_take(cx_global* g, void* out, const char* at) {
    g_check(at);
    SCHED(g = sched_global(g); if (sched_mine()) (void)sched_step(ST_TAKE, g->id, g, 0, at);)
    G_ORDER(g, at, 0);
    g_lock(g);
    for (;;) {
        /* A static library that has stopped gives none, and puts back nothing. */
        if (G_TOLD()) break;
        if (g->state == G_FULL) {
            memcpy(out, g->value, g->size);
            g->state = G_LENT;
            g->lent_to = &g_me;
            G_ORDER(g, at, 1);
            g_unlock(g);
            SCHED(sched_got(1);)
            return 1;
        }
        if (g->state == G_EMPTY || g->lent_to == &g_me) break;
        g->waiting++;
        g_wait(g);
        g->waiting--;
    }
    g_unlock(g);
    return 0;
}

cx_bool cx_global_put(cx_global* g, void* value, void* old, const char* at) {
    g_check(at);
    SCHED(g = sched_global(g); if (sched_mine()) (void)sched_step(ST_PUT, g->id, g, 0, at);)
    g_lock(g);
    G_ORDER(g, at, 2);
    /* Under the cell's lock, so the value either goes in before the library's end empties the
     * cell, or is the caller's to drop. */
    if (G_TOLD()) {
        g_unlock(g);
        memcpy(old, value, g->size);
        return 1;
    }
    cx_bool had = g->state == G_FULL;
    if (had) memcpy(old, g->value, g->size);
    memcpy(g->value, value, g->size);
    g->state = G_FULL;
    g->lent_to = 0;
    if (g->waiting) g_wake(g);
    g_unlock(g);
    return had;
}

/* --- threads ------------------------------------------------------------------------------- */

typedef struct {
    void (*run)(void*);
    void* task;
    cx_u32 run_of; /* in a static library, the run the thread that started it works for */
    cx_u64 number; /* the `number`th thread `Thread.spawn` started, for its name */
} thread_start;

static cx_u64 spawned;

static void begin(thread_start* s) {
    void (*run)(void*) = s->run;
    void* task = s->task;
    cx_u32 run_of = s->run_of;
    cx_thread_name_spawned(s->number);
    cx_free(s, sizeof *s);
    cx_service_enter();
#ifdef CX_STATICLIB
    /* A panic on the thread ends it here, and the host hears of it (CLX-407). */
    cx_staticlib_thread(run, task, run_of);
#else
    (void)run_of;
    run(task);
#endif
    SCHED(cx_sched_thread_ends();)
    cx_service_leave();
}

#ifdef _WIN32
static DWORD WINAPI thread_main(LPVOID p) {
    begin((thread_start*)p);
    return 0;
}
#else
static void* thread_main(void* p) {
    begin((thread_start*)p);
    return NULL;
}
#endif

cx_Thread cx_thread_spawn(void (*run)(void*), void* task) {
    if (!SCHED_MINE()) cx_test_dirty();
    /* Its task, and what the thread makes from it, would outlive the heap (CLX-74). */
    if (cx_in_plugin()) cx_panic_text("std.thread", "a plugin's call can't start a thread, which would outlive its heap");
    SCHED(if (sched_spawns()) return (cx_Thread){sched_spawn(run, task)};)
    thread_start* s = (thread_start*)cx_alloc(sizeof *s);
    s->run = run;
    s->task = task;
    s->number = __atomic_add_fetch(&spawned, 1, __ATOMIC_RELAXED);
#ifdef CX_STATICLIB
    s->run_of = cx_staticlib_run_now();
#else
    s->run_of = 0;
#endif
    /* Counted before it starts, so a program that ends at once knows a thread is running. */
    cx_service_started();
#ifdef _WIN32
    HANDLE h;
    if (cx_os_thread(&h, thread_main, s)) cx_panic_text("std.thread", "can't start a thread");
    return (cx_Thread){(cx_u64)(uintptr_t)h};
#else
    pthread_t t;
    if (cx_os_thread(&t, thread_main, s)) cx_panic_text("std.thread", "can't start a thread");
    return (cx_Thread){(cx_u64)t};
#endif
}

void cx_thread_join(cx_Thread* t, const char* at) {
    if (cx_in_parallel()) {
        cx_panic_text(at, "a thread can't be joined inside a `parallel for`, which would wait on timing");
    }
    SCHED(if (t->h & SCHED_THREAD) {
        cx_u32 id = (cx_u32)t->h;
        (void)sched_step(ST_JOIN, id, 0, id, at);
        return;
    })
#ifdef _WIN32
    HANDLE h = (HANDLE)(uintptr_t)t->h;
    WaitForSingleObject(h, INFINITE);
    CloseHandle(h);
#else
    pthread_join((pthread_t)t->h, NULL);
#endif
}

/* A thread that's dropped without `join` carries on by itself until it ends, or the program does. */
void cx_drop_Thread(cx_Thread* t) {
    if (!t->h) return;
    SCHED(if (t->h & SCHED_THREAD) return;)
#ifdef _WIN32
    CloseHandle((HANDLE)(uintptr_t)t->h);
#else
    pthread_detach((pthread_t)t->h);
#endif
}
