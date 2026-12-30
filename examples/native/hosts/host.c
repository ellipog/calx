/* What a program in C does with jobs.dll: gives it work, is called back from its thread, cancels,
 * stops being called, calls the library from inside the callback, and ends it with work left. Nothing
 * here depends on how fast anything runs: a callback is held open for as long as something else needs
 * it to be running. */
#ifndef _WIN32
#define _POSIX_C_SOURCE 200809L /* clock_gettime, which plain C has not */
#define _DARWIN_C_SOURCE 1      /* ru_maxrss, which macOS leaves out with only the line above */
#endif
#include <stdio.h>
#include <string.h>

#include "jobs.h"

#ifdef _WIN32
#include <windows.h>
#include <psapi.h>
typedef HANDLE thread;
typedef HANDLE event;
#define THREAD(name) static DWORD WINAPI name(void* given)
static void event_new(event* e) { *e = CreateEventW(NULL, TRUE, FALSE, NULL); }
static void event_set(event* e) { SetEvent(*e); }
static int event_wait(event* e, unsigned ms) { return WaitForSingleObject(*e, ms) == WAIT_OBJECT_0; }
static thread thread_start(LPTHREAD_START_ROUTINE f, void* given) { return CreateThread(NULL, 0, f, given, 0, NULL); }
static void thread_join(thread t) { WaitForSingleObject(t, INFINITE); CloseHandle(t); }
static void thread_yield(void) { Sleep(0); }
/* The most memory this program has had at once, in KB. */
static long long most_memory(void) {
    PROCESS_MEMORY_COUNTERS m;
    memset(&m, 0, sizeof m);
    GetProcessMemoryInfo(GetCurrentProcess(), &m, sizeof m);
    return (long long)(m.PeakPagefileUsage / 1024);
}
#else
#include <pthread.h>
#include <sched.h>
#include <sys/resource.h>
#include <time.h>
typedef pthread_t thread;
typedef struct { pthread_mutex_t lock; pthread_cond_t change; int is; } event;
#define THREAD(name) static void* name(void* given)
static void event_new(event* e) {
    pthread_mutex_init(&e->lock, NULL);
    pthread_cond_init(&e->change, NULL);
    e->is = 0;
}
static void event_set(event* e) {
    pthread_mutex_lock(&e->lock);
    e->is = 1;
    pthread_cond_broadcast(&e->change);
    pthread_mutex_unlock(&e->lock);
}
static int event_wait(event* e, unsigned ms) {
    struct timespec until;
    int is;
    clock_gettime(CLOCK_REALTIME, &until);
    until.tv_sec += ms / 1000;
    until.tv_nsec += (long)(ms % 1000) * 1000000;
    if (until.tv_nsec >= 1000000000) { until.tv_sec++; until.tv_nsec -= 1000000000; }
    pthread_mutex_lock(&e->lock);
    while (!e->is && pthread_cond_timedwait(&e->change, &e->lock, &until) == 0) {}
    is = e->is;
    pthread_mutex_unlock(&e->lock);
    return is;
}
static thread thread_start(void* (*f)(void*), void* given) {
    thread t;
    pthread_create(&t, NULL, f, given);
    return t;
}
static void thread_join(thread t) { pthread_join(t, NULL); }
static void thread_yield(void) { sched_yield(); }
static long long most_memory(void) {
    struct rusage u;
    memset(&u, 0, sizeof u);
    getrusage(RUSAGE_SELF, &u);
#ifdef __APPLE__
    return (long long)u.ru_maxrss / 1024;
#else
    return (long long)u.ru_maxrss;
#endif
}
#endif

/* Long enough that only something that hangs takes it. */
#define LONG 20000

static void say(const char* what, long long n) { printf("%s: %lld\n", what, n); }

/* What a callback is given to write to. Only the library's thread touches it until a call that waits
 * for that thread has returned. */
typedef struct {
    int calls, done, cancelled;
    unsigned long long jobs[64], sums[64];
    int statuses[64];
    /* The first call sets `entered`, and waits for `leave`, if `hold` is set. */
    int hold;
    event entered, leave;
    /* What the library said to calls made from inside. */
    int inside[4];
    int reenter;
} watcher;

static void watcher_new(watcher* w) {
    memset(w, 0, sizeof *w);
    event_new(&w->entered);
    event_new(&w->leave);
}

static int32_t give(const char* text, unsigned long long* number) {
    jobs_bytes b;
    uint64_t n = 0;
    uint32_t taken = 0;
    int32_t status;
    b.bytes = (const uint8_t*)text;
    b.size = (uint32_t)strlen(text);
    b.reserved = 0;
    status = jobs_give(&b, 1, &n, &taken);
    if (number) *number = n;
    return status;
}

static void on_job(uint8_t* context, const jobs_result* r) {
    watcher* w = (watcher*)(void*)context;
    int i = w->calls++;
    if (i < 64) {
        w->jobs[i] = r->job;
        w->sums[i] = r->sum;
        w->statuses[i] = r->status;
    }
    if (r->status == 0) w->done++; else w->cancelled++;
    if (w->reenter && i == 0) {
        w->inside[0] = jobs_end(1, NULL);
        w->inside[1] = jobs_unwatch();
        w->inside[2] = jobs_watch(on_job, context);
        w->inside[3] = give("from inside", NULL);
    }
    if (w->hold && i == 0) {
        event_set(&w->entered);
        event_wait(&w->leave, LONG);
    }
}

static void told(const watcher* w) {
    int i;
    for (i = 0; i < w->calls && i < 64; i++) {
        printf("  job %llu: %d %016llx\n", w->jobs[i], w->statuses[i], w->sums[i]);
    }
}

static void counted(const jobs_counts* c) {
    printf("  taken %llu, done %llu, cancelled %llu, unheard %llu\n", (unsigned long long)c->taken,
           (unsigned long long)c->done, (unsigned long long)c->cancelled, (unsigned long long)c->unheard);
}

static void in_order(void) {
    watcher w;
    jobs_bytes b[3];
    uint64_t numbers[3];
    uint32_t taken = 0;
    jobs_counts c;
    int i;
    watcher_new(&w);
    memset(b, 0, sizeof b);
    b[0].bytes = (const uint8_t*)"a"; b[0].size = 1;
    b[1].bytes = (const uint8_t*)"foobar"; b[1].size = 6;
    b[2].bytes = (const uint8_t*)"\0\0"; b[2].size = 2;
    say("start", jobs_start(1));
    say("watch", jobs_watch(on_job, (uint8_t*)&w));
    say("give three", jobs_give(b, 3, numbers, &taken));
    say("taken", taken);
    for (i = 0; i < 3; i++) say("number", (long long)numbers[i]);
    b[1].size = 0;
    say("one of three is bad", jobs_give(b, 3, numbers, &taken));
    say("taken", taken);
    say("end", jobs_end(1, &c));
    told(&w);
    counted(&c);
}

static void full_and_cancelled(void) {
    watcher w;
    jobs_counts c;
    unsigned long long first = 0, n[10];
    int i;
    watcher_new(&w);
    w.hold = 1;
    jobs_start(1);
    jobs_watch(on_job, (uint8_t*)&w);
    give("first", &first);
    say("the callback runs", event_wait(&w.entered, LONG));
    for (i = 0; i < 9; i++) {
        int32_t s = give("more", &n[i]);
        if (s != 0) printf("job %d more: %d\n", i + 1, s);
    }
    say("cancel one that waits", jobs_cancel(n[2]));
    say("again", jobs_cancel(n[2]));
    say("cancel the one that runs", jobs_cancel(first));
    say("cancel one there never was", jobs_cancel(12345));
    event_set(&w.leave);
    say("end", jobs_end(1, &c));
    say("calls", w.calls);
    say("the fourth was", w.statuses[3]);
    counted(&c);
}

typedef struct { event returned; int32_t status; } stopper;

THREAD(unwatch) {
    stopper* s = (stopper*)given;
    s->status = jobs_unwatch();
    event_set(&s->returned);
    return 0;
}

static void not_called_after(void) {
    watcher w;
    stopper s;
    jobs_counts c;
    thread t;
    watcher_new(&w);
    w.hold = 1;
    event_new(&s.returned);
    s.status = -1;
    jobs_start(1);
    jobs_watch(on_job, (uint8_t*)&w);
    give("first", NULL);
    give("second", NULL);
    event_wait(&w.entered, LONG);
    t = thread_start(unwatch, &s);
    say("unwatch returns while the callback runs", event_wait(&s.returned, 50));
    event_set(&w.leave);
    say("and once it has ended", event_wait(&s.returned, LONG));
    thread_join(t);
    say("with", s.status);
    /* The library has forgotten where this is, so it can be anything now. */
    memset(&w.calls, 0x55, sizeof w.calls);
    give("third", NULL);
    say("end", jobs_end(1, &c));
    say("untouched", w.calls == 0x55555555);
    /* The second job came either just before `jobs_unwatch` got its turn, or after. */
    say("all done", c.done == 3);
    say("the third unheard", c.unheard == 1 || c.unheard == 2);
}

static void from_inside(void) {
    watcher w;
    jobs_counts c;
    watcher_new(&w);
    w.reenter = 1;
    w.hold = 1;
    jobs_start(1);
    jobs_watch(on_job, (uint8_t*)&w);
    give("first", NULL);
    event_wait(&w.entered, LONG);
    say("end, inside", w.inside[0]);
    say("unwatch, inside", w.inside[1]);
    say("watch, inside", w.inside[2]);
    say("give, inside", w.inside[3]);
    event_set(&w.leave);
    say("end", jobs_end(1, &c));
    say("calls", w.calls);
    counted(&c);
}

static void on_busy(uint8_t* context, const jobs_result* r) {
    volatile int turns = 0;
    *(unsigned long long*)(void*)context = r->job;
    while (turns < 10000) turns++;
    give("and another", NULL);
}

/* Each callback gives the next job, so there's always more to do. A call that waits for the callback gets
 * its turn at once all the same, and not only when the library's thread happens to lose. */
static void not_kept_waiting(void) {
    int round;
    unsigned long long late = 0;
    event never;
    event_new(&never);
    for (round = 0; round < 20; round++) {
        unsigned long long last = 0, now = 0;
        jobs_start(1);
        jobs_watch(on_busy, (uint8_t*)&last);
        give("first", NULL);
        give("second", NULL);
        /* Until the library's thread is well under way. */
        event_wait(&never, 2);
        /* Jobs are numbered in order, so what was called for one after this came while it waited. */
        give("third", &now);
        jobs_unwatch();
        if (last > now) late += last - now;
        jobs_end(0, NULL);
    }
    say("kept waiting", late > 1000);
}

#define ASKERS 16

typedef struct { watcher w; event stop; } crowd;

THREAD(asker) {
    crowd* c = (crowd*)given;
    int i;
    while (!event_wait(&c->stop, 0)) {
        for (i = 0; i < 100; i++) jobs_watch(on_job, (uint8_t*)&c->w);
    }
    return 0;
}

/* Threads that change the callback without a pause don't keep the library's thread from its work. */
static void not_held_up(void) {
    crowd c;
    jobs_counts counts;
    thread t[ASKERS];
    int i;
    watcher_new(&c.w);
    event_new(&c.stop);
    jobs_start(1);
    jobs_watch(on_job, (uint8_t*)&c.w);
    for (i = 0; i < ASKERS; i++) t[i] = thread_start(asker, &c);
    for (i = 0; i < 200; i++) {
        while (give("among many", NULL) == 3) thread_yield();
    }
    say("end among many", jobs_end(1, &counts));
    event_set(&c.stop);
    for (i = 0; i < ASKERS; i++) thread_join(t[i]);
    say("calls", c.w.calls);
    counted(&counts);
}

THREAD(let_go) {
    watcher* w = (watcher*)given;
    /* `jobs_end` waits for the callback, which waits for this. */
    event_wait(&w->entered, LONG);
    event_set(&w->leave);
    return 0;
}

static void end_with_work_left(void) {
    watcher w;
    jobs_counts c;
    thread t;
    int i;
    watcher_new(&w);
    w.hold = 1;
    jobs_start(1);
    jobs_watch(on_job, (uint8_t*)&w);
    for (i = 0; i < 5; i++) give("work", NULL);
    t = thread_start(let_go, &w);
    say("end without finishing", jobs_end(0, &c));
    thread_join(t);
    say("told of every one", w.calls == 5 && w.done + w.cancelled == 5);
    say("all counted", c.taken == 5 && c.done + c.cancelled == 5 && c.unheard == 0);
    say("give after the end", give("late", NULL));
    say("end again", jobs_end(1, NULL));
}

#define GIVERS 4
#define EACH 200

THREAD(giver) {
    int i;
    (void)given;
    for (i = 0; i < EACH; i++) {
        while (give("from a thread", NULL) == 3) thread_yield();
    }
    return 0;
}

static void many_threads(void) {
    watcher w;
    jobs_counts c;
    thread t[GIVERS];
    int i;
    watcher_new(&w);
    jobs_start(1);
    jobs_watch(on_job, (uint8_t*)&w);
    for (i = 0; i < GIVERS; i++) t[i] = thread_start(giver, NULL);
    for (i = 0; i < GIVERS; i++) thread_join(t[i]);
    say("end", jobs_end(1, &c));
    say("calls", w.calls);
    counted(&c);
}

/* Gives the library `n` jobs of 64 KB each, and ends it once they're done. */
static void large_ones(int n) {
    static uint8_t bytes[1 << 16];
    jobs_counts c;
    jobs_bytes b;
    uint64_t number;
    uint32_t taken;
    int i;
    b.bytes = bytes;
    b.size = sizeof bytes;
    b.reserved = 0;
    jobs_start(1);
    for (i = 0; i < n; i++) {
        bytes[i % sizeof bytes]++;
        while (jobs_give(&b, 1, &number, &taken) == 3) thread_yield();
    }
    jobs_end(1, &c);
    say("large jobs done", (long long)c.done);
}

/* The library frees what it allocates, so it needs no more for many jobs than for a few. If it kept the
 * bytes of each, the second 2,000 would take 125 MB. */
static void kept_nothing(void) {
    long long before;
    large_ones(100);
    before = most_memory();
    large_ones(2000);
    say("more jobs take more memory", most_memory() - before > 32 * 1024);
}

int main(void) {
    jobs_counts c;
    setvbuf(stdout, NULL, _IONBF, 0);
    calx_init();
    say("give before the start", give("early", NULL));
    say("end before the start", jobs_end(1, NULL));
    say("unwatch before the start", jobs_unwatch());
    say("cancel before the start", jobs_cancel(1));
    say("another version", jobs_start(2));
    say("watch nothing", jobs_watch(NULL, NULL));
    in_order();
    full_and_cancelled();
    not_called_after();
    from_inside();
    not_kept_waiting();
    not_held_up();
    end_with_work_left();
    many_threads();
    kept_nothing();

    /* A debug build of the library counts what it allocated and never freed, and gives 102 if there's any.
     * No thread of its own is left here that could still have some. */
    say("shutdown with every job done", calx_shutdown());
    calx_init();
    say("end after that", jobs_end(1, NULL));

    /* A program should call `jobs_end` first. This one doesn't, to test that the whole library can end
     * with its thread still waiting for work, and start again. */
    jobs_start(1);
    give("left behind", NULL);
    say("shutdown", calx_shutdown());
    calx_init();
    say("start", jobs_start(1));
    give("new", NULL);
    say("end", jobs_end(1, &c));
    counted(&c);
    say("shutdown", calx_shutdown());
    return 0;
}
