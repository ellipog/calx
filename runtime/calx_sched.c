/* std.schedule: threads one at a time, in an order that's chosen (docs/std/schedule.md).
 *
 * A check runs its body over and over. In each run every thread `Thread.spawn` starts is a real
 * thread, but only one goes at a time: before it does anything another thread could notice, a step,
 * it says what that is, and whose step is next is chosen here, from the choices the check gave and
 * then by a rule. So a run is told by its choices, and the same choices give the same run.
 *
 * This file takes calx_thread.c's place, which it holds, in a program that uses std.schedule, and
 * no other program has any of it. A thread no check runs does what it does everywhere: `me` is null
 * there, and each function only looks at that.
 *
 * One lock guards all of `S`, and only the thread whose turn it is changes anything else, so what's
 * between two steps needs none. */

#define CX_SCHED 1
#include "calx_rt.h"


/* The steps there are. std/schedule.calx has the same numbers. */
enum {
    ST_START = 1, /* a thread's first */
    ST_SEND,
    ST_NEXT,
    ST_WAIT,
    ST_WAIT_FOR,
    ST_OPEN,    /* a queue has another sender, made from its receiver */
    ST_CLOSE_S, /* a sender goes */
    ST_CLOSE_R, /* a receiver goes */
    ST_JOIN,
    ST_SLEEP,
    ST_NOW, /* a clock is read */
    ST_TAKE,
    ST_PUT,
    ST_LOAD, /* atomics */
    ST_STORE,
    ST_UPDATE,
    ST_CHOOSE,
    ST_POINT,
    ST_TOOK, /* a `next`, `wait` or `wait_for` that takes a message, as `effect` gives it */
    /* std.sync's. A thread that sleeps on a word looks at it, and is asleep unless it has changed.
     * Its next step is waking up, which it can take once another thread has woken it. So a store
     * without a wake leaves it asleep, as it can outside a check. */
    ST_ASLEEP, /* looks at a word, and goes to sleep on it */
    ST_AWAKE,  /* wakes up */
    ST_AWAKE_FOR, /* or its time runs out */
    ST_WAKE,   /* wakes one that sleeps on a word: any, which is a choice */
    ST_WAKE_ALL,
    ST_LOCK,
    ST_TRY,
    ST_GIVE,
    ST_EVENT, /* waits for the first of some events */
    ST_EVENT_FOR,
    ST_SET,
    ST_RESET
};

static int sched_mine(void);
static cx_u32 sched_run_now(void);
static cx_u32 sched_object(void);
static cx_u32 sched_step(cx_u32 kind, cx_u32 object, const void* on, cx_u64 n, const char* at);
static void sched_got(cx_u32 got);
static void sched_yields(void);
static void sched_queue(cx_queue* q, cx_u32 kind, cx_u64 ns, const char* at);
static cx_global* sched_global(cx_global* g);
static void sched_sent(cx_queue* q);
static void sched_took(cx_queue* q);
static void sched_wait_ended(cx_u64 ns);
void cx_sched_thread_ends(void);
int cx_sched_claimed(void);
static cx_u64 sched_spawn(void (*run)(void*), void* task);
static int sched_spawns(void);
/* A run's thread, as `Thread` holds it, which no thread of the system's is. */
#define SCHED_THREAD ((cx_u64)1 << 63)

#include <stdint.h>
#include <stdio.h>
#ifndef _WIN32
#include <unistd.h>
#endif

/* The thread implementation installs the probe macros after system declarations. */
#include "calx_thread.c"

/* What std/schedule.calx calls, by the names it has there (CLX-279). They aren't in calx_rt.h, since a
 * library can't have any of them. */
CX_FN(cx_bool, cx_sched_inside, (void));
CX_FN(cx_u32, cx_sched_claim, (void));
CX_FN(void, cx_sched_release, (void));
CX_FN(void, cx_sched_begin, (const cx_u32* choices, cx_usize n, cx_u32 sleep_from, cx_u64 sleep, cx_u32 mode, cx_u64 seed,
                             cx_u32 changes, cx_u64 about, cx_u64 most, cx_u64 order, cx_bool keep));
CX_FN(cx_u32, cx_sched_end, (cx_u64 ms));
CX_FN(cx_usize, cx_sched_steps, (void));
CX_FN(cx_u64, cx_sched_step, (cx_usize i, cx_u32 part));
CX_FN(cx_u64, cx_sched_ran, (cx_u32 part));
CX_FN(cx_u64, cx_sched_thread, (cx_u32 i, cx_u32 part));
CX_FN(cx_bool, cx_sched_depends, (cx_u32 a, cx_u32 ao, cx_u32 b, cx_u32 bo));
CX_FN(const cx_u8*, cx_sched_text, (cx_u32 part, cx_usize i));
CX_FN(cx_usize, cx_sched_text_len, (cx_u32 part, cx_usize i));
CX_FN(cx_u32, cx_sched_choose, (cx_u32 n));
CX_FN(void*, cx_sched_place, (const void* p));
CX_FN(void, cx_sched_point, (void));
/* And what std's modules call in place of the runtime's own, in a program that uses std.schedule. */
CX_FN(void, cx_sched_sleep, (cx_u64 ns));
CX_FN(cx_u64, cx_sched_clock_ns, (void));
CX_FN(cx_i64, cx_sched_clock_unix_ms, (void));
CX_FN(void, cx_sched_crypto_random, (cx_u8* p, cx_usize n));

/* In calx_rt.c. */
int cx_sched_run(void (*run)(void*), void* arg, void (*sink)(int stream, const void* p, size_t n), cx_u64 order);
CX_COLD void cx_sched_leave(void);
CX_COLD void cx_sched_fail(const char* what);
void cx_foreign_threads(void);
void cx_thread_set_name(const cx_u8* p, cx_usize n);
const char* cx_sched_name(void);
const cx_u8* cx_panic_caught(cx_u32 part);
void cx_panic_caught_done(void);

enum { MOST_THREADS = 64, NAME = 32, ADDRESSES = 4096 };
/* A thread that has gone this many steps on end lets another go, if it's the rule that chooses, so
 * one that waits by looking again and again doesn't keep out what it waits for. */
enum { TURNS = 100 };

/* How a run ended. std/schedule.calx has the same numbers. */
enum { RUN_FINE = 1, RUN_PANIC, RUN_WAITING, RUN_LONG, RUN_KNOWN, RUN_THREADS, RUN_NO_ROOM };

typedef struct {
    cx_u32 kind, object;
    const void* on; /* the queue, or the `Global`'s cell */
    cx_u64 n;       /* a time, or how many there are to choose from, or the thread to join */
    const char* at;
} op_t;

typedef struct {
    int made; /* its system thread runs */
#ifdef _WIN32
    HANDLE h;
    CONDITION_VARIABLE turn;
#else
    pthread_t h;
    pthread_cond_t turn;
#endif
    void (*run)(void*);
    void* task;
    const void* mine; /* what names it to a `Global`'s cell */
    int given;   /* there's something for it to run in this run */
    int done;    /* it has ended, in this run */
    int ended;   /* and by itself, not since the run was over */
    int leaving; /* it's jumping out, since the run is over */
    int yields;  /* its last step found nothing, or was a wait */
    const cx_u32* asleep; /* the word it sleeps on */
    int woken;   /* and whether another has woken it */
    op_t op;     /* what it does next */
    cx_u32 born; /* the step it was started in, counted from 1 */
    cx_u64 priority;
    char name[NAME];
} thread_t;

typedef struct {
    cx_u32 thread, kind, object, options, choice, first, values, value, got, printed, message;
    cx_u64 enabled, sleep;
    const char* at;
} step_t;

static struct {
#ifdef _WIN32
    SRWLOCK lock;
    CONDITION_VARIABLE over_cv;
#else
    pthread_mutex_t lock;
    pthread_cond_t over_cv;
#endif
    const void* owner; /* the thread whose check it is, by its `g_me`, or null */
    cx_u32 run; /* counts the runs, so a queue knows whose it is */
    cx_u32 objects;
    int over; /* how the run ended, once it has */
    int stop;
    cx_u32 by; /* the thread that panicked */
    thread_t t[MOST_THREADS];
    cx_u32 threads, live;
    cx_u32 turn, in_a_row;
    cx_u64 clock, random;

    /* What the check asked for. */
    const cx_u32* choices;
    cx_usize choices_n, choice_at;
    int bad;
    cx_u32 sleep_from;
    cx_u64 sleep;
    cx_u32 mode;
    cx_u64 most;
    cx_u64 change[8]; /* the steps at which PCT lowers the thread that runs */
    cx_u32 changes;
    cx_u64 lowest;
    cx_u64 order;
    int keep;

    step_t* steps;
    cx_usize steps_n, steps_cap;
    cx_u64 sent, took;
    cx_u64 in_loops; /* the steps that iterations of a `parallel for` took */
    unsigned char* out;
    cx_usize out_n, out_cap;
    char message[2048], where[512];
    cx_usize address[ADDRESSES];
    cx_u32 address_id[ADDRESSES];
    cx_u32 addresses;
    struct shadow {
        cx_global* of;
        cx_global* cell;
        struct shadow* next;
    }* shadows;
} S = {
#ifdef _WIN32
    .lock = SRWLOCK_INIT,
    .over_cv = CONDITION_VARIABLE_INIT,
#else
    .lock = PTHREAD_MUTEX_INITIALIZER,
    .over_cv = PTHREAD_COND_INITIALIZER,
#endif
};

static _Thread_local thread_t* me;
static _Thread_local int starting; /* this thread's next `Thread.spawn` starts a run */

#ifdef _WIN32
static void s_lock(void) { AcquireSRWLockExclusive(&S.lock); }
static void s_unlock(void) { ReleaseSRWLockExclusive(&S.lock); }
static void s_wait(CONDITION_VARIABLE* c) { SleepConditionVariableSRW(c, &S.lock, INFINITE, 0); }
static void s_wait_ms(CONDITION_VARIABLE* c, cx_u32 ms) { SleepConditionVariableSRW(c, &S.lock, ms, 0); }
static void s_wake(CONDITION_VARIABLE* c) { WakeAllConditionVariable(c); }
#else
static void s_lock(void) { pthread_mutex_lock(&S.lock); }
static void s_unlock(void) { pthread_mutex_unlock(&S.lock); }
static void s_wait(pthread_cond_t* c) { pthread_cond_wait(c, &S.lock); }
static void s_wait_ms(pthread_cond_t* c, cx_u32 ms) {
    struct timespec t;
    clock_gettime(CLOCK_REALTIME, &t);
    t.tv_nsec += (long)ms * 1000000L;
    t.tv_sec += t.tv_nsec / 1000000000L;
    t.tv_nsec %= 1000000000L;
    pthread_cond_timedwait(c, &S.lock, &t);
}
static void s_wake(pthread_cond_t* c) { pthread_cond_broadcast(c); }
#endif

static int sched_mine(void) { return me != 0; }
static cx_u32 sched_run_now(void) { return me ? S.run : 0; }
static cx_u32 sched_object(void) { return ++S.objects; }
static void sched_sent(cx_queue* q) {
    if (!me) return;
    S.sent++;
    S.steps[S.steps_n - 1].message = ++q->sent;
}
static void sched_took(cx_queue* q) {
    if (!me) return;
    S.took++;
    S.steps[S.steps_n - 1].message = ++q->took;
}

static cx_u64 random_next(void) {
    cx_u64 z = S.random += 0x9E3779B97F4A7C15ull;
    z = (z ^ (z >> 30)) * 0xBF58476D1CE4E5B9ull;
    z = (z ^ (z >> 27)) * 0x94D049BB133111EBull;
    return z ^ (z >> 31);
}

/* What a step does, where that's less than its kind could: one that takes a message there already
 * is doesn't care who closes the queue, nor what's sent after it. */
static cx_u32 effect(const op_t* o) {
    if (o->kind >= ST_NEXT && o->kind <= ST_WAIT_FOR && ((const cx_queue*)o->on)->len) return ST_TOOK;
    return o->kind;
}

/* Whether two atomics, as `cx_sched_atomic` numbers them, share a byte. */
static int overlap(cx_u32 a, cx_u32 b) { return !a || !b || (a >> 8 == b >> 8 && (a & b & 0xFF)); }

/* Whether the order of two steps of different threads can matter. When it can't, both orders lead
 * to the same state, and neither lets the other's thread go on or stops it. Kinds are as `effect`
 * gives them. A message and the step that takes it matter to each other, which std/schedule.calx
 * knows by their numbers; for any other message sent, the queue's order is the same either way. */
static int depends(cx_u32 a, cx_u32 ao, cx_u32 b, cx_u32 bo) {
    if (a > b) {
        cx_u32 k = a, o = ao;
        a = b;
        ao = bo;
        b = k;
        bo = o;
    }
    if (b >= ST_ASLEEP) {
        /* A thread asleep for a time moves the clock if that runs out. */
        if (a == ST_NOW) return b == ST_AWAKE_FOR || b == ST_EVENT_FOR;
        if (b <= ST_WAKE_ALL) {
            /* Going to sleep reads the word, and so does running out of time. Two that wake leave the
             * same threads awake either way, once every choice of which has been tried. */
            if (a == ST_STORE || a == ST_UPDATE) return (b == ST_ASLEEP || b == ST_AWAKE_FOR) && overlap(ao, bo);
            return a >= ST_ASLEEP && a < ST_WAKE && b >= ST_WAKE && overlap(ao, bo);
        }
        if (b <= ST_GIVE) return a >= ST_LOCK && ao == bo;
        /* 0 is several events. */
        return a >= ST_EVENT && !(a == ST_SET && b == ST_SET) && (ao == bo || !ao || !bo);
    }
    if (b == ST_TOOK) return (a == ST_TOOK || a == ST_CLOSE_R || (a >= ST_NEXT && a <= ST_WAIT_FOR)) && ao == bo;
    switch (a) {
    case ST_SEND: return (b == ST_SEND || b == ST_NEXT || b == ST_WAIT || b == ST_WAIT_FOR || b == ST_CLOSE_R) && ao == bo;
    /* Finding nothing changes nothing, so two that do are the same either way. */
    case ST_NEXT: return b == ST_CLOSE_R && ao == bo;
    case ST_WAIT: return (b == ST_OPEN || b == ST_CLOSE_S || b == ST_CLOSE_R) && ao == bo;
    /* A wait that ends for its time moves the clock. */
    case ST_WAIT_FOR: return b == ST_NOW || (b >= ST_OPEN && b <= ST_CLOSE_R && ao == bo);
    case ST_CLOSE_R: return b == ST_CLOSE_R && ao == bo;
    case ST_SLEEP: return b == ST_NOW;
    case ST_TAKE:
    case ST_PUT: return b <= ST_PUT && ao == bo;
    case ST_LOAD: return (b == ST_STORE || b == ST_UPDATE) && overlap(ao, bo);
    case ST_STORE:
    case ST_UPDATE: return b <= ST_UPDATE && overlap(ao, bo);
    case ST_POINT: return b == ST_POINT;
    default: return 0;
    }
}

static int can_go(const thread_t* t) {
    const op_t* o = &t->op;
    switch (o->kind) {
    case ST_WAIT: {
        const cx_queue* q = (const cx_queue*)o->on;
        return q->len || !q->senders;
    }
    case ST_JOIN: return S.t[o->n].done;
    case ST_TAKE: {
        const cx_global* g = (const cx_global*)o->on;
        return g->state != G_LENT || g->lent_to == t->mine;
    }
    case ST_AWAKE: return t->woken;
    case ST_LOCK: return !*(const cx_u32*)o->on;
    case ST_EVENT:
        for (cx_u64 i = 0; i < o->n; i++) {
            if (*((const cx_u32* const*)o->on)[i]) return 1;
        }
        return 0;
    default: return 1;
    }
}

static void finish(int how) {
    if (S.over) return;
    S.over = how;
    s_wake(&S.over_cv);
}

/* The next choice, of `n`, or `n` when the check gave none for it. */
static cx_u32 given(cx_u32 n) {
    if (S.choice_at == S.choices_n) return n;
    cx_u32 c = S.choices[S.choice_at++];
    if (c >= n) {
        S.bad = 1;
        c = 0;
    }
    return c;
}

/* The threads that can go, as bits, and in `order` the one the rule takes first, then the others by
 * number, going round. */
static cx_u32 options(cx_u32* order, cx_u64* enabled) {
    cx_u64 can = 0;
    for (cx_u32 i = 0; i < S.threads; i++) {
        if (!S.t[i].done && can_go(&S.t[i])) can |= (cx_u64)1 << i;
    }
    *enabled = can;
    if (!can) return 0;
    cx_u32 from = S.turn;
    const thread_t* t = &S.t[from];
    if (!(can >> from & 1) || t->yields || S.in_a_row >= TURNS) from = from + 1 == S.threads ? 0 : from + 1;
    cx_u32 n = 0;
    for (cx_u32 k = 0, i = from; k < S.threads; k++, i = i + 1 == S.threads ? 0 : i + 1) {
        if (can >> i & 1) order[n++] = i;
    }
    return n;
}

/* How many threads sleep on a word that nothing has woken yet. */
static cx_u32 sleepers(const void* word) {
    cx_u32 n = 0;
    for (cx_u32 i = 0; i < S.threads; i++) n += !S.t[i].done && S.t[i].asleep == word && !S.t[i].woken;
    return n;
}

/* Chooses whose step is next, and lets it go. Its step is counted as done from here on, since
 * nothing else can go before it is. */
static void pick(void) {
    if (S.over) return;
    cx_u32 order[MOST_THREADS];
    cx_u64 enabled;
    cx_u32 n = options(order, &enabled);
    if (!n) {
        finish(S.live ? RUN_WAITING : RUN_FINE);
        return;
    }
    if (S.steps_n >= S.most) {
        finish(RUN_LONG);
        return;
    }
    cx_u32 c = n;
    if (S.steps_n >= S.sleep_from && !(enabled & ~S.sleep)) {
        /* Every step from here on is one an earlier run took first. */
        finish(RUN_KNOWN);
        return;
    }
    if (n > 1) c = given(n);
    else c = 0;
    if (c == n) {
        c = 0;
        if (S.mode == 1) {
            c = (cx_u32)(random_next() % n);
        } else if (S.mode == 2) {
            for (cx_u32 k = 0; k < S.changes; k++) {
                if (S.change[k] == S.steps_n) S.t[S.turn].priority = --S.lowest;
            }
            if (S.t[S.turn].yields || S.in_a_row >= TURNS) S.t[S.turn].priority = --S.lowest;
            for (cx_u32 k = 1; k < n; k++) {
                if (S.t[order[k]].priority > S.t[order[c]].priority) c = k;
            }
        } else if (S.steps_n >= S.sleep_from) {
            while (S.sleep >> order[c] & 1) c++;
        }
    }
    cx_u32 who = order[c];
    thread_t* t = &S.t[who];
    op_t* o = &t->op;
    cx_u64 asleep = S.steps_n >= S.sleep_from ? S.sleep : 0;
    if (S.steps_n >= S.sleep_from) {
        S.sleep &= ~((cx_u64)1 << who);
        cx_u32 does = effect(o);
        for (cx_u32 i = 0; i < S.threads; i++) {
            if ((S.sleep >> i & 1) && depends(effect(&S.t[i].op), S.t[i].op.object, does, o->object)) S.sleep &= ~((cx_u64)1 << i);
        }
    }
    if (S.steps_n == S.steps_cap) {
        cx_usize cap = S.steps_cap ? S.steps_cap * 2 : 256;
        step_t* steps = (step_t*)realloc(S.steps, cap * sizeof *steps);
        if (!steps) {
            finish(RUN_NO_ROOM);
            return;
        }
        S.steps = steps;
        S.steps_cap = cap;
    }
    step_t* s = &S.steps[S.steps_n++];
    memset(s, 0, sizeof *s);
    s->thread = who;
    s->kind = o->kind;
    s->object = o->object;
    s->options = n;
    s->choice = c;
    s->first = order[0];
    s->enabled = enabled;
    s->sleep = asleep;
    s->at = o->at;
    s->printed = (cx_u32)S.out_n;
    if (o->kind == ST_CHOOSE || o->kind == ST_WAKE) {
        s->values = o->kind == ST_CHOOSE ? (cx_u32)o->n : sleepers(o->on);
        if (s->values > 1) {
            s->value = given(s->values);
            if (s->value == s->values) s->value = S.mode ? (cx_u32)(random_next() % s->values) : 0;
        }
    }
    S.in_a_row = who == S.turn ? S.in_a_row + 1 : 1;
    S.turn = who;
    t->yields = 0;
    s_wake(&t->turn);
}

/* The step this thread takes next. It comes back once the step has been chosen, with which of `n`
 * was, for a choice, or leaves the run if that's over. */
static cx_u32 sched_step(cx_u32 kind, cx_u32 object, const void* on, cx_u64 n, const char* at) {
    thread_t* t = me;
    s_lock();
    t->op = (op_t){kind, object, on, n, at};
    /* Its iterations go one at a time here, so what two do at once isn't among the orders. A choice
     * is the iteration's own. */
    if (kind != ST_CHOOSE && cx_in_parallel()) S.in_loops++;
    if (S.keep) {
        strncpy(t->name, cx_sched_name(), NAME - 1);
    }
    cx_usize was = S.steps_n;
    pick();
    /* `pick` chose this thread, or another, which comes to choose this one later. */
    while (!S.stop && (S.over || S.steps_n == was || &S.t[S.turn] != t)) s_wait(&t->turn);
    if (S.stop) {
        t->leaving = 1;
        s_unlock();
        cx_sched_leave();
    }
    cx_u32 v = S.steps[S.steps_n - 1].value;
    s_unlock();
    return v;
}

static void sched_got(cx_u32 got) {
    if (me) S.steps[S.steps_n - 1].got = got;
}
static void sched_yields(void) {
    if (me) me->yields = 1;
}

static void sched_queue(cx_queue* q, cx_u32 kind, cx_u64 ns, const char* at) {
    if (!me) return;
    if (q->run != S.run) {
        /* An end from outside that's dropped here changes nothing another thread of the run sees. */
        if (kind == ST_CLOSE_S || kind == ST_CLOSE_R) return;
        cx_panic_text(at, "a queue made outside what std.schedule runs can't be used inside it, since it would keep its "
                          "messages from one run to the next");
    }
    (void)sched_step(kind, q->id, q, ns, at);
}

static void sched_wait_ended(cx_u64 ns) {
    S.clock += ns;
    me->yields = 1;
}

/* Each run has a cell of its own for each `Global`, empty as it starts. */
static cx_global* sched_global(cx_global* g) {
    if (!me) return g;
    for (struct shadow* s = S.shadows; s; s = s->next) {
        if (s->of == g) return s->cell;
    }
    struct shadow* s = (struct shadow*)malloc(sizeof *s);
    cx_global* c = (cx_global*)malloc(sizeof *c + (g->size ? g->size : 1));
    if (!s || !c) cx_panic_capacity();
    *c = *g;
#ifdef _WIN32
    InitializeSRWLock(&c->lock);
    InitializeConditionVariable(&c->back);
#else
    pthread_mutex_init(&c->lock, NULL);
    pthread_cond_init(&c->back, NULL);
#endif
    c->value = (unsigned char*)(c + 1);
    c->state = G_EMPTY;
    c->lent_to = 0;
    c->waiting = 0;
    c->id = sched_object();
    s->of = g;
    s->cell = c;
    s->next = S.shadows;
    S.shadows = s;
    return c;
}

static void sink(int stream, const void* p, size_t n) {
    (void)stream;
    if (!S.keep || S.out_n + n > (1u << 20)) return;
    if (S.out_n + n > S.out_cap) {
        cx_usize cap = S.out_cap ? S.out_cap * 2 : 4096;
        while (cap < S.out_n + n) cap *= 2;
        unsigned char* q = (unsigned char*)realloc(S.out, cap);
        if (!q) return;
        S.out = q;
        S.out_cap = cap;
    }
    memcpy(S.out + S.out_n, p, n);
    S.out_n += n;
}

/* A thread of the check's, which runs one of the body's in each run that has as many. */
static void thread_loop(thread_t* t) {
    cx_u32 id = (cx_u32)(t - S.t);
    cx_service_enter();
    me = t;
    t->mine = &g_me;
    for (;;) {
        s_lock();
        while (!t->given) s_wait(&t->turn);
        while (!S.stop && (S.over || &S.t[S.turn] != t || !S.steps_n || S.steps[S.steps_n - 1].thread != id)) s_wait(&t->turn);
        int go = !S.stop;
        s_unlock();
        if (go) {
            if (id) cx_thread_name_spawned(id);
            else cx_thread_set_name((const cx_u8*)"main", 4);
            if (!cx_sched_run(t->run, t->task, sink, S.order)) {
                if (!t->leaving) {
                    s_lock();
                    if (!S.over) {
                        S.by = id;
                        snprintf(S.message, sizeof S.message, "%s", (const char*)cx_panic_caught(0));
                        snprintf(S.where, sizeof S.where, "%s", (const char*)cx_panic_caught(1));
                        if (S.keep) snprintf(t->name, NAME, "%s", cx_sched_name());
                        finish(RUN_PANIC);
                    }
                    s_unlock();
                }
                cx_panic_caught_done();
            }
        }
        s_lock();
        t->given = 0;
        t->done = 1;
        S.live--;
        if (!S.stop) {
            t->ended = 1;
            pick();
        }
        s_wake(&S.over_cv);
        s_unlock();
    }
}

#ifdef _WIN32
static DWORD WINAPI sched_main(LPVOID p) {
    thread_loop((thread_t*)p);
    return 0;
}
#else
static void* sched_main(void* p) {
    thread_loop((thread_t*)p);
    return NULL;
}
#endif

/* Whether `Thread.spawn` on this thread starts one of a run's. */
static int sched_spawns(void) { return me || starting; }

/* The run can't go on, as `how` says: ends it, and this thread's part in it, holding the lock. */
static CX_COLD void sched_give_up(int how) {
    finish(how);
    thread_t* t = me;
    while (!S.stop) s_wait(&t->turn);
    t->leaving = 1;
    s_unlock();
    cx_sched_leave();
}

static cx_u64 sched_spawn(void (*run)(void*), void* task) {
    s_lock();
    starting = 0;
    if (S.threads == MOST_THREADS) sched_give_up(RUN_THREADS);
    cx_u32 id = S.threads++;
    thread_t* t = &S.t[id];
    t->run = run;
    t->task = task;
    t->done = t->ended = t->leaving = t->yields = t->woken = 0;
    t->asleep = 0;
    t->op = (op_t){ST_START, 0, 0, 0, ""};
    t->born = (cx_u32)S.steps_n;
    t->name[0] = 0;
    /* PCT: a place among the others at random. */
    t->priority = ((cx_u64)1 << 32) + (random_next() >> 32);
    t->given = 1;
    S.live++;
    if (!t->made) {
#ifdef _WIN32
        InitializeConditionVariable(&t->turn);
#else
        pthread_cond_init(&t->turn, NULL);
#endif
        if (cx_os_thread(&t->h, sched_main, t)) {
            /* The system has no more. */
            S.threads--;
            S.live--;
            t->given = 0;
            if (me) sched_give_up(RUN_NO_ROOM);
            finish(RUN_NO_ROOM);
            s_unlock();
            return SCHED_THREAD | id;
        }
        t->made = 1;
    }
    /* The first is started by the check itself, which then waits for the run to end. */
    if (!me) pick();
    else s_wake(&t->turn);
    s_unlock();
    return SCHED_THREAD | id;
}

/* --- for std/schedule.calx ------------------------------------------------------------------ */

/* Whether this thread is one a check runs. */
cx_bool cx_sched_inside(void) { return me != 0; }

/* Takes `S` for a check on this thread, for all its runs and for reading what each did, until
 * `cx_sched_release`: 0, or why it can't, which is that this thread is one of a check's or has it
 * already, as a value's `drop` may find (1), that another thread has it (2), or that this is a
 * plugin's call, which can't start a thread (3). A panic that's caught outside the check releases it. */
cx_u32 cx_sched_claim(void) {
    if (me || cx_sched_claimed()) return 1;
    if (cx_in_plugin()) return 3;
    const void* none = NULL;
    if (!__atomic_compare_exchange_n(&S.owner, &none, &g_me, 0, __ATOMIC_ACQUIRE, __ATOMIC_RELAXED)) return 2;
    cx_foreign_threads();
    return 0;
}

int cx_sched_claimed(void) { return __atomic_load_n(&S.owner, __ATOMIC_RELAXED) == &g_me; }

void cx_sched_release(void) {
    if (cx_sched_claimed()) __atomic_store_n(&S.owner, NULL, __ATOMIC_RELEASE);
}

/* Sets up a run: the choices to start with, and then `mode`: the rule's (0), any thread at random
 * (1), or the one with the highest priority, changed at `changes` steps of about `about` (2). From
 * step `sleep_from` on, the threads in `sleep` don't go first. The thread started next is the
 * run's first. This thread has claimed `S`. */
void cx_sched_begin(const cx_u32* choices, cx_usize n, cx_u32 sleep_from, cx_u64 sleep, cx_u32 mode, cx_u64 seed,
                    cx_u32 changes, cx_u64 about, cx_u64 most, cx_u64 order, cx_bool keep) {
    S.run++;
    S.objects = S.threads = S.live = S.turn = S.in_a_row = 0;
    S.over = S.stop = S.bad = 0;
    S.clock = 0;
    S.random = seed;
    S.choices = choices;
    S.choices_n = n;
    S.choice_at = 0;
    S.sleep_from = sleep_from;
    S.sleep = sleep;
    S.mode = mode;
    S.most = most;
    S.order = order;
    S.keep = keep;
    S.changes = changes > 8 ? 8 : changes;
    S.lowest = (cx_u64)1 << 31;
    for (cx_u32 k = 0; k < S.changes; k++) S.change[k] = 1 + random_next() % (about ? about : 1);
    S.steps_n = S.out_n = 0;
    S.sent = S.took = S.in_loops = 0;
    S.message[0] = S.where[0] = 0;
    if (S.addresses) memset(S.address, 0, sizeof S.address);
    S.addresses = 0;
    starting = 1;
}

/* Waits for the run to end, and gives how it did. If it goes on for `ms` without a step, a thread of
 * it waits for something the check doesn't run, or works that long. It can't be stopped, and it uses
 * what the check's caller lent the body, so the check can't return either: the process ends here. */
cx_u32 cx_sched_end(cx_u64 ms) {
    s_lock();
    cx_usize steps = S.steps_n;
    cx_u64 since = now_ns();
    while (!S.over) {
        s_wait_ms(&S.over_cv, 200);
        if (S.over) break;
        if (S.steps_n != steps) {
            steps = S.steps_n;
            since = now_ns();
        } else if (now_ns() - since > ms * 1000000u) {
            char who[48] = "the body", what[512];
            if (S.turn) snprintf(who, sizeof who, "thread %u of the body", (unsigned)S.turn);
            snprintf(what, sizeof what,
                     "std.schedule: %s has taken no step for %u s: it waits for something the check doesn't run, or "
                     "works that long on end. The program ends here, as that can't be stopped and still uses what the "
                     "body does\n",
                     who, (unsigned)(ms / 1000));
            cx_sched_fail(what);
        }
    }
    /* Those still waiting jump out, holding what they held, as a panic that's caught does. */
    S.stop = 1;
    for (cx_u32 i = 0; i < S.threads; i++) s_wake(&S.t[i].turn);
    while (S.live) s_wait(&S.over_cv);
    cx_u32 how = (cx_u32)S.over;
    struct shadow* s = S.shadows;
    S.shadows = 0;
    s_unlock();
    while (s) {
        struct shadow* next = s->next;
        if (how == RUN_FINE && s->cell->state == G_FULL && s->cell->drop) s->cell->drop(s->cell->value);
        free(s->cell);
        free(s);
        s = next;
    }
    return how;
}

cx_usize cx_sched_steps(void) { return S.steps_n; }

/* What the run did: of step `i`, its thread (0), kind (1), object (2), how many threads could go
 * (3), which of them was chosen (4), the first of them (5), how many values there were (6), which
 * was chosen (7), what came of it (8), where in the output it started (9) and the threads that could
 * go (10) those an earlier run took first (11), as bits, and which of the queue's
 * messages it sent or took, from 1 (12). Like all that tells of a run, it's for the thread that has
 * claimed `S`, between two of its runs. */
cx_u64 cx_sched_step(cx_usize i, cx_u32 part) {
    const step_t* s = &S.steps[i];
    switch (part) {
    case 0: return s->thread;
    case 1: return s->kind;
    case 2: return s->object;
    case 3: return s->options;
    case 4: return s->choice;
    case 5: return s->first;
    case 6: return s->values;
    case 7: return s->value;
    case 8: return s->got;
    case 9: return s->printed;
    case 10: return s->enabled;
    case 11: return s->sleep;
    default: return s->message;
    }
}

/* Of the run: how many threads it had (0), how many messages nothing took (1), the thread that
 * panicked (2), whether a choice it was given wasn't there (3), how many choices it
 * used (4), how many steps the iterations of its `parallel for` loops took (5), and how long its
 * output is (6). */
cx_u64 cx_sched_ran(cx_u32 part) {
    switch (part) {
    case 0: return S.threads;
    case 1: return S.sent - S.took;
    case 2: return S.by;
    case 3: return (cx_u64)S.bad;
    case 4: return S.choice_at;
    case 5: return S.in_loops;
    default: return S.out_n;
    }
}

/* Of thread `i`: the kind of what it would do next (0), and its object (1), the step it was started
 * in, from 1 (2), whether it ended (3), and of what it would do next, its effect (4) and which of
 * the queue's messages that sends or takes (5). */
cx_u64 cx_sched_thread(cx_u32 i, cx_u32 part) {
    const thread_t* t = &S.t[i];
    switch (part) {
    case 0: return t->op.kind;
    case 1: return t->op.kind == ST_JOIN ? t->op.n : t->op.object;
    case 2: return t->born;
    case 3: return (cx_u64)t->ended;
    case 4: return effect(&t->op);
    default: {
        const cx_queue* q = (const cx_queue*)t->op.on;
        return effect(&t->op) == ST_TOOK ? q->took + 1 : t->op.kind == ST_SEND ? q->sent + 1 : 0;
    }
    }
}

cx_bool cx_sched_depends(cx_u32 a, cx_u32 ao, cx_u32 b, cx_u32 bo) { return depends(a, ao, b, bo) != 0; }

/* Text: what the panic said (0), where (1), thread `i`'s name (2), where step `i` was (3), and what
 * thread `i` waits at (4), and what the run printed (5). */
const cx_u8* cx_sched_text(cx_u32 part, cx_usize i) {
    const char* s;
    switch (part) {
    case 0: s = S.message; break;
    case 1: s = S.where; break;
    case 2: s = S.t[i].name; break;
    case 3: s = S.steps[i].at; break;
    case 4: s = S.t[i].op.at; break;
    default: s = (const char*)S.out; break;
    }
    return (const cx_u8*)(s ? s : "");
}
cx_usize cx_sched_text_len(cx_u32 part, cx_usize i) { return part == 5 ? S.out_n : strlen((const char*)cx_sched_text(part, i)); }

/* One of `n`, from 0. */
cx_u32 cx_sched_choose(cx_u32 n) {
    if (!me) cx_panic_text("std.schedule.choose", "there's nothing to choose outside a check of std.schedule");
    if (!n) cx_panic_text("std.schedule.choose", "there's nothing to choose from");
    return sched_step(ST_CHOOSE, 0, 0, n, "");
}

/* A pointer to what's only looked at, as std.schedule's `Body` keeps one. */
void* cx_sched_place(const void* p) { return (void*)(uintptr_t)p; }

void cx_sched_point(void) {
    if (me) (void)sched_step(ST_POINT, 0, 0, 0, "");
}

/* --- what the program's own C calls in such a program ---------------------------------------- */

/* A number for `size` bytes of memory at `p`: that of the 8 bytes it's in, then a bit for each of those
 * it covers, so a half and the whole count as the same. It's 0, which might be any, once there are too
 * many to tell apart, and for one across two words. */
static cx_u32 address_id(const void* p, cx_u32 size) {
    cx_u32 id = 0;
    cx_usize word = (cx_usize)(uintptr_t)p >> 3;
    cx_u32 from = (cx_u32)((uintptr_t)p & 7);
    cx_usize h = word * 0x9E3779B1u % ADDRESSES;
    while (S.address[h] && S.address[h] != word) h = h + 1 == ADDRESSES ? 0 : h + 1;
    if (S.address[h]) {
        id = S.address_id[h];
    } else if (S.addresses < ADDRESSES / 2) {
        S.address[h] = word;
        S.address_id[h] = id = ++S.addresses;
    }
    return id && from + size <= 8 ? id << 8 | (((cx_u32)1 << size) - 1) << from : 0;
}

/* Before an atomic access of `size` bytes at `p`. */
void cx_sched_atomic(const void* p, cx_u32 kind, cx_u32 size) {
    if (me) (void)sched_step(kind, address_id(p, size), 0, 0, "");
}

/* --- what std.sync's part of the runtime calls in such a program ------------------------------- */

/* The run this thread is in, or 0, and a number for something it makes. */
cx_u32 cx_sched_run_now(void) { return sched_run_now(); }
cx_u32 cx_sched_object(void) { return sched_object(); }

/* As `cx_sync_wait` in calx_sync.c, but for waking up for no reason, which no check tries. */
cx_i32 cx_sched_word_wait(const cx_u32* word, cx_u32 seen, cx_u64 ns) {
    cx_u32 id = address_id(word, 4);
    (void)sched_step(ST_ASLEEP, id, word, 0, "");
    if (__atomic_load_n(word, __ATOMIC_ACQUIRE) != seen) return 0;
    sched_got(1);
    me->woken = 0;
    me->asleep = word;
    (void)sched_step(ns == ~(cx_u64)0 ? ST_AWAKE : ST_AWAKE_FOR, id, word, ns, "");
    me->asleep = 0;
    if (me->woken) {
        sched_got(1);
        return 0;
    }
    sched_wait_ended(ns);
    return __atomic_load_n(word, __ATOMIC_ACQUIRE) != seen ? 0 : -1;
}

void cx_sched_word_wake(const cx_u32* word, int all) {
    (void)sched_step(all ? ST_WAKE_ALL : ST_WAKE, address_id(word, 4), word, 0, "");
    cx_u32 skip = S.steps[S.steps_n - 1].value;
    for (cx_u32 i = 0; i < S.threads; i++) {
        thread_t* t = &S.t[i];
        if (t->done || t->asleep != word || t->woken || (!all && skip--)) continue;
        t->woken = 1;
        sched_got(1);
        if (!all) break;
    }
}

/* A lock's word is 0 when it's free. Gives whether this thread may have it now. */
int cx_sched_lock_take(const cx_u32* word, cx_u32 id, int wait) {
    (void)sched_step(wait ? ST_LOCK : ST_TRY, id, word, 0, "");
    if (*word) return 0;
    sched_got(1);
    return 1;
}
void cx_sched_lock_give(cx_u32 id) { (void)sched_step(ST_GIVE, id, 0, 0, ""); }

/* Waits until one of `n` events is set, by the words that say so, or its time runs out. `id` is the
 * event's, or 0 for several. */
void cx_sched_event_wait(const cx_u32* const* set, cx_usize n, cx_u32 id, cx_u64 ns) {
    (void)sched_step(ns == ~(cx_u64)0 ? ST_EVENT : ST_EVENT_FOR, id, set, n, "");
    for (cx_usize i = 0; i < n; i++) {
        if (*set[i]) {
            sched_got(1);
            return;
        }
    }
    sched_wait_ended(ns);
}
void cx_sched_event_set(cx_u32 id) { (void)sched_step(ST_SET, id, 0, 0, ""); }
void cx_sched_event_reset(cx_u32 id, const cx_u32* set) {
    (void)sched_step(ST_RESET, id, 0, 0, "");
    sched_got(*set);
}

void cx_sched_sleep(cx_u64 ns) {
    if (!me) {
        cx_thread_sleep(ns);
        return;
    }
    (void)sched_step(ST_SLEEP, 0, 0, ns, "");
    S.clock += ns;
    me->yields = 1;
}

cx_u64 cx_clock_ns(void);
cx_u64 cx_sched_clock_ns(void) {
    if (!me) return cx_clock_ns();
    (void)sched_step(ST_NOW, 0, 0, 0, "");
    return 1000000000u + S.clock;
}

cx_i64 cx_clock_unix_ms(void);
cx_i64 cx_sched_clock_unix_ms(void) {
    if (!me) return cx_clock_unix_ms();
    (void)sched_step(ST_NOW, 0, 0, 0, "");
    /* The start of 2026. */
    return 1767225600000 + (cx_i64)(S.clock / 1000000u);
}

/* Random bytes that are the same in every run, from the thread and how many it has had. */
void cx_crypto_random(cx_u8* p, cx_usize n);
void cx_sched_crypto_random(cx_u8* p, cx_usize n) {
    static _Thread_local cx_u32 run;
    static _Thread_local cx_u64 x;
    if (!me) {
        cx_crypto_random(p, n);
        return;
    }
    if (run != S.run) {
        run = S.run;
        x = (cx_u64)(me - S.t) * 0xD6E8FEB86659FD93ull + 1;
    }
    for (cx_usize i = 0; i < n; i++) {
        x = x * 6364136223846793005ull + 1442695040888963407ull;
        p[i] = (cx_u8)(x >> 56);
    }
}
