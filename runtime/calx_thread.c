/* std.thread: the threads a program's core runs its services on, and the queues they talk to the
 * rest through (D49, D121). Linked only into programs that use them.
 *
 * A queue is a ring of messages, each `size` bytes, moved in and out by copying their bytes: a
 * Calx value has one owner, so a message the queue holds is the queue's until a receiver takes
 * it. A lock guards the ring, with a condition a waiting receiver sleeps on. The queue counts its
 * ends, and the last one to go frees it, with any messages still in it. Once every receiver has
 * gone, nothing could take a message, so the queue drops those it holds and every one sent
 * after; once every sender has gone, `wait` gives `none` when the ring is empty, which is how a
 * service's loop ends. */

#include "calx_rt.h"

#include <string.h>

#ifdef _WIN32
#define WIN32_LEAN_AND_MEAN
#include <windows.h>
#else
#include <pthread.h>
#include <time.h>
#endif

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
};

/* How long a thread waits on an empty queue before it counts as idle and gives back the memory it
 * keeps for itself, in calx_alloc.c (CLX-117). */
#define IDLE_NS 2000000000ull
void cx_alloc_idle(void);

/* The plugin heap this thread's call runs in, or null, and whether a block is in it (calx_alloc.c,
 * CLX-74). */
extern _Thread_local void* cx_ph_cur;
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
 * without the queue's lock, then waits on. A timed wait is woken early, as a condition's can be,
 * so it's counted again from the clock each time round. */
#ifdef CX_STATICLIB
/* A static library's thread stops waiting once the library has stopped, and gets `none`. */
#define Q_TOLD() cx_staticlib_told()
#else
#define Q_TOLD() 0
#endif

static void q_wait_until(cx_queue* q, int limited, cx_u64 limit) {
    cx_u64 idle_at = 0;
    int idle = 0;
    while (!q->len && q->senders && !Q_TOLD()) {
        cx_u64 now = now_ns();
        if (!idle_at) idle_at = now + IDLE_NS;
        if (limited && now >= limit) return;
        if (!idle && now >= idle_at) {
            idle = 1;
            q_unlock(q);
            cx_alloc_idle();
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
static void q_mine(const cx_queue* q, const char* at) {
    if (__builtin_expect(cx_ph_cur != NULL, 0) && !cx_ph_mine(q)) {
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
    return (cx_Receiver){q};
}

cx_Sender cx_queue_sender(const cx_Receiver* r) {
    cx_queue* q = r->q;
    q_mine(q, "std.thread");
    q_lock(q);
    q->senders++;
    q_unlock(q);
    return (cx_Sender){q};
}

cx_Sender cx_queue_share_sender(const cx_Sender* s) {
    cx_queue* q = s->q;
    q_mine(q, "std.thread");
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
    q_lock(q);
    if (!q->receivers) {
        /* Nothing can ever take it. */
        q_unlock(q);
        if (q->drop) q->drop(message);
        return;
    }
    if (q->len == q->cap) {
        cx_usize cap = q->cap ? q->cap * 2 : 16;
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

/* Takes the first message into `out`, under the lock. */
static void take(cx_queue* q, void* out) {
    memcpy(out, q->ring + q->head * q->size, q->size);
    q->head = q->head + 1 == q->cap ? 0 : q->head + 1;
    q->len--;
}

cx_bool cx_queue_next(const cx_Receiver* r, void* out, const char* at) {
    q_check(r->q, at);
    cx_queue* q = r->q;
    q_lock(q);
    cx_bool got = q->len != 0;
    if (got) take(q, out);
    q_unlock(q);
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
static void waiters_take(void) { pthread_mutex_lock(&waiters_lock); }
static void waiters_give(void) { pthread_mutex_unlock(&waiters_lock); }
#endif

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
    if (!__atomic_load_n(&cx_staticlib_wake, __ATOMIC_SEQ_CST)) __atomic_store_n(&cx_staticlib_wake, q_wake_waiters, __ATOMIC_SEQ_CST);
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
#ifdef CX_STATICLIB
    q_waiter me;
    q_waiting(&me, q);
#endif
    q_lock(q);
    q_wait_until(q, 0, 0);
    cx_bool got = q->len != 0;
    if (got) take(q, out);
    q_unlock(q);
#ifdef CX_STATICLIB
    q_waited(&me);
#endif
    return got;
}

/* As `cx_queue_wait`, but for at most `ns`: no message then is none, as a closed queue's is. */
cx_bool cx_queue_wait_for(const cx_Receiver* r, void* out, cx_u64 ns, const char* at) {
    q_check(r->q, at);
    cx_queue* q = r->q;
#ifdef CX_STATICLIB
    q_waiter me;
    q_waiting(&me, q);
#endif
    q_lock(q);
    if (!q->len && q->senders && ns) {
        cx_u64 now = now_ns();
        /* So far off it can't come, it's the same as no limit. */
        cx_u64 limit = now + ns;
        q_wait_until(q, limit > now, limit);
    }
    cx_bool got = q->len != 0;
    if (got) take(q, out);
    q_unlock(q);
#ifdef CX_STATICLIB
    q_waited(&me);
#endif
    return got;
}

/* A moved-out end is zero, and dropping it does nothing. */
void cx_drop_Sender(cx_Sender* s) {
    cx_queue* q = s->q;
    if (!q) return;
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
    cx_test_dirty();
    /* Its task, and what the thread makes from it, would outlive the heap (CLX-74). */
    if (cx_ph_cur) cx_panic_text("std.thread", "a plugin's call can't start a thread, which would outlive its heap");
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
#ifdef _WIN32
    CloseHandle((HANDLE)(uintptr_t)t->h);
#else
    pthread_detach((pthread_t)t->h);
#endif
}
