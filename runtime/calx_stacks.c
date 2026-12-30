/* std.stacks: the stacks of the program's threads, read while it runs (CLX-850), and an end to the
 * program that works when the rest of it doesn't. Linked only into programs that use them.
 *
 * A look asks each thread in the runtime's list (calx_rt.c) for its stack, and waits for them all
 * at once, for as long as the program gave it:
 *
 * - On Linux and macOS each is sent SIGURG, whose handler walks the thread's own stack, on the
 *   signal stack every thread has, into memory the look made ready. The system ignores a SIGURG
 *   nothing handles, so one that arrives too late does no harm. The handler is there only while a
 *   look runs, and a SIGURG that isn't a look's goes to the handler that was there before, since
 *   other code in the process, as Go's runtime in a library does, uses the signal too. It's
 *   installed with SA_RESTART, so a call the system can start again isn't cut short.
 * - Windows stops one thread at a time, while its registers and its stack are copied, and walks
 *   the copy once the thread runs on. A stopped thread may hold any lock, such as the heap's, so
 *   nothing between stopping it and letting it go takes one.
 *
 * Nothing here allocates with the runtime's allocator or C's: what stopped the program may be a
 * thread that has one of their locks. Only naming the calls does, in calx_trace.c, which comes
 * after. A thread the system won't stop, as one that waits for a disk that doesn't answer, doesn't
 * answer the look either: then it's what the system says of it that's kept.
 *
 * Looks are made one at a time. A look holds the list's lock only while it asks the threads, or
 * while one is stopped, so others start and end as it waits: one that ends leaves what the look
 * has of it to the look. */
#ifndef _WIN32
#define _GNU_SOURCE
#endif
#include "calx_rt.h"

#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#ifdef _WIN32
#if _WIN32_WINNT < 0x0602
#undef _WIN32_WINNT
#define _WIN32_WINNT 0x0602
#endif
#define WIN32_LEAN_AND_MEAN
#include <windows.h>
#else
#include <errno.h>
#if defined(__arm__)
#include "calx_rt_internal.h"
#define backtrace cx_backtrace /* musl has none (calx_armv7.c) */
#else
#include <execinfo.h>
#endif
#include <fcntl.h>
#include <pthread.h>
#include <setjmp.h>
#include <signal.h>
#include <sys/mman.h>
#include <sys/ucontext.h>
#include <time.h>
#include <unistd.h>
#ifdef __APPLE__
#include <dlfcn.h>
#include <mach/mach.h>
#else
#include <sys/syscall.h>
#endif
#endif
#include "calx_probe.h"

CX_COLD void cx_panic_text(const char* at, const char* message);
void cx_test_dirty(void);
#ifdef _WIN32
int cx_os_thread_hidden(HANDLE* thread, LPTHREAD_START_ROUTINE run, void* arg);
#else
int cx_os_thread_hidden(pthread_t* thread, void* (*run)(void*), void* arg);
#endif
void cx_thread_set_name(const cx_u8* p, cx_usize n);
extern void (*cx_look_thread_ends)(struct cx_look* look);

#define LOOK_FRAMES 128 /* the innermost calls kept of each stack */
#define OWN_FRAMES 8    /* and more for the handler's own, which are left out */

/* How far a look at a thread is. */
enum { LOOK_NONE, LOOK_ASKED, LOOK_TAKING, LOOK_DONE, LOOK_ENDED };
/* Whose what it finds is: the thread's, to give back as it ends, or, while a look goes on, the
 * look's, which gives it back if the thread has ended by then. */
enum { OF_THREAD, OF_LOOK, OF_LOOK_ALONE };

/* What a look finds of a thread. */
typedef struct cx_look {
    int step, owner;
    int read;   /* whether the thread's calls could be read */
    int more;   /* whether it had more than are kept */
    cx_u32 n;
    cx_u64 id;
    cx_u64 cpu_ns; /* the processor time it had used */
#if defined(_WIN32)
    const cx_thread_rec* of; /* the thread, while `owner` isn't OF_LOOK_ALONE */
#elif defined(__APPLE__)
    mach_port_t port;
#endif
    char name[CX_NAME_CAP];
    char state[192]; /* what the system says of a thread that didn't answer */
    cx_ctx_list context;
    /* Return addresses, the innermost first. The first is one past the instruction it was at. */
    void* frames[LOOK_FRAMES + OWN_FRAMES];
} cx_look;

/* A look's, copied out of the threads' own once it's over. */
typedef struct {
    cx_usize bytes, n;
    cx_look looks[];
} look_set;

/* --- the system's memory ------------------------------------------------------------------- */

#ifdef _WIN32
static void* pages_take(cx_usize n) { return VirtualAlloc(NULL, n, MEM_RESERVE | MEM_COMMIT, PAGE_READWRITE); }
static void pages_give(void* p, cx_usize n) {
    (void)n;
    VirtualFree(p, 0, MEM_RELEASE);
}
static void nap(cx_u64 ns) { Sleep((DWORD)((ns + 999999) / 1000000)); }
#else
static void* pages_take(cx_usize n) {
    void* p = mmap(NULL, n, PROT_READ | PROT_WRITE, MAP_PRIVATE | MAP_ANONYMOUS, -1, 0);
    return p == MAP_FAILED ? NULL : p;
}
static void pages_give(void* p, cx_usize n) { munmap(p, n); }
static void nap(cx_u64 ns) {
    struct timespec t = {(time_t)(ns / 1000000000ull), (long)(ns % 1000000000ull)};
    nanosleep(&t, NULL);
}
#endif

static void look_give(cx_look* s) { pages_give(s, sizeof *s); }

/* As a thread leaves the list, with the list's lock held. */
static void look_thread_ends(cx_look* s) {
    int asked = LOOK_ASKED;
    __atomic_compare_exchange_n(&s->step, &asked, LOOK_ENDED, 0, __ATOMIC_ACQ_REL, __ATOMIC_ACQUIRE);
    if (__atomic_exchange_n(&s->owner, OF_LOOK_ALONE, __ATOMIC_ACQ_REL) == OF_THREAD) look_give(s);
}

static int look_ended(const cx_look* s) { return __atomic_load_n(&s->owner, __ATOMIC_ACQUIRE) == OF_LOOK_ALONE; }

/* The thread may be changing its name. */
static void name_of(cx_look* s, const cx_thread_rec* t) {
    memcpy(s->name, t->name, CX_NAME_CAP);
    s->name[CX_NAME_CAP - 1] = 0;
}

/* A thread's memory for looks, made at the first one, with what can be said of the thread without
 * asking it: only with the list's lock, and in a look. Null without the memory. One a look before
 * this one gave up on while it was being taken is left as it is, and soon done. */
static cx_look* look_start(cx_thread_rec* t) {
    if (!t->look) t->look = (cx_look*)pages_take(sizeof(cx_look));
    cx_look* s = t->look;
    if (!s) return NULL;
    __atomic_store_n(&s->owner, OF_LOOK, __ATOMIC_RELEASE);
    if (__atomic_load_n(&s->step, __ATOMIC_ACQUIRE) == LOOK_TAKING) return s;
    s->read = s->more = 0;
    s->n = 0;
    s->id = t->id;
    s->cpu_ns = 0;
    s->state[0] = 0;
    name_of(s, t);
    cx_thread_context(t, 0, &s->context);
#if defined(_WIN32)
    s->of = t;
#elif defined(__APPLE__)
    s->port = pthread_mach_thread_np((pthread_t)t->os);
#endif
    __atomic_store_n(&s->step, LOOK_ASKED, __ATOMIC_RELEASE);
    return s;
}

/* --- reading one stack --------------------------------------------------------------------- */

#ifdef _WIN32

/* The room a stack is copied to, as big as a thread's stack with some to spare, of which only what
 * has been needed is memory. */
#define COPY_ROOM (((cx_usize)8 << 20) + ((cx_usize)64 << 10))
static unsigned char* copy;
static cx_usize copy_size;

static int copy_ready(cx_usize n) {
    n = (n + 0xFFFF) & ~(cx_usize)0xFFFF;
    if (n > COPY_ROOM) return 0;
    if (!copy) copy = (unsigned char*)VirtualAlloc(NULL, COPY_ROOM, MEM_RESERVE, PAGE_READWRITE);
    if (!copy) return 0;
    if (n <= copy_size) return 1;
    if (!VirtualAlloc(copy, n, MEM_COMMIT, PAGE_READWRITE)) return 0;
    copy_size = n;
    return 1;
}

static cx_u64 cpu_of(HANDLE t) {
    FILETIME made, ended, kernel, user;
    if (!GetThreadTimes(t, &made, &ended, &kernel, &user)) return 0;
    cx_u64 k = ((cx_u64)kernel.dwHighDateTime << 32) | kernel.dwLowDateTime;
    cx_u64 u = ((cx_u64)user.dwHighDateTime << 32) | user.dwLowDateTime;
    return (k + u) * 100;
}

#if defined(_M_ARM64) || defined(__aarch64__)
#define CONTEXT_PC(c) ((c)->Pc)
#define CONTEXT_SP(c) ((c)->Sp)
#define RETURN_BACK 4
#else
#define CONTEXT_PC(c) ((c)->Rip)
#define CONTEXT_SP(c) ((c)->Rsp)
#define RETURN_BACK 1
#endif

/* Walks the copy of the stack from `sp` to `top`. What the frames and the registers keep of
 * addresses in the stack, such as the caller's frame pointer, is moved to the copy first: anything
 * there that looks like one, since the walk uses no other value from the stack but the return
 * addresses. As debuggers and profilers do, a caller's function is looked up at its call, since a
 * call that never returns can be a function's last instruction, whose return address is in the next. */
static void walk_copy(cx_look* s, CONTEXT* c, DWORD64 sp, DWORD64 top) {
    DWORD64 low = (DWORD64)(uintptr_t)copy, high = low + (top - sp);
#define MOVED(v) ((v) >= sp && (v) < top ? (v) - sp + low : (v))
    for (DWORD64* p = (DWORD64*)copy; (DWORD64)(uintptr_t)p + 8 <= high; p++) *p = MOVED(*p);
#if defined(_M_ARM64) || defined(__aarch64__)
    for (int i = 0; i < 31; i++) c->X[i] = MOVED(c->X[i]);
#else
    DWORD64* regs[] = {&c->Rbx, &c->Rbp, &c->Rsi, &c->Rdi, &c->R12, &c->R13, &c->R14, &c->R15};
    for (size_t i = 0; i < sizeof regs / sizeof regs[0]; i++) *regs[i] = MOVED(*regs[i]);
#endif
    CONTEXT_SP(c) = low;
#undef MOVED
    for (int depth = 0; CONTEXT_PC(c); depth++) {
        DWORD64 pc = CONTEXT_PC(c), at = CONTEXT_SP(c), base = 0;
        if (s->n == LOOK_FRAMES) {
            s->more = 1;
            break;
        }
        s->frames[s->n++] = (void*)(uintptr_t)(depth ? pc : pc + 1);
        PRUNTIME_FUNCTION fn = RtlLookupFunctionEntry(depth ? pc - RETURN_BACK : pc, &base, NULL);
        if (fn) {
            void* data;
            DWORD64 frame;
#if defined(_M_ARM64) || defined(__aarch64__)
            DWORD64 control = depth ? pc - RETURN_BACK : pc;
#else
            DWORD64 control = pc;
#endif
            RtlVirtualUnwind(UNW_FLAG_NHANDLER, base, control, fn, c, &data, &frame, NULL);
        } else if (depth == 0) {
            /* A function that keeps nothing on the stack, which has no entry. */
#if defined(_M_ARM64) || defined(__aarch64__)
            c->Pc = c->Lr;
#else
            c->Rip = *(DWORD64*)(uintptr_t)at;
            c->Rsp += 8;
#endif
        } else {
            break; /* not a function the system knows */
        }
        DWORD64 next = CONTEXT_SP(c);
        if (next < at || next < low || next >= high || (CONTEXT_PC(c) == pc && next == at)) break;
    }
}

/* The lowest address from `sp` up to `top` that can be read. A function that has moved the stack
 * pointer down and not used the new part yet can have it in a page that isn't memory yet, or in the
 * one that makes the stack grow, which any read uses up. */
static DWORD64 readable_from(DWORD64 sp, DWORD64 top) {
    MEMORY_BASIC_INFORMATION m;
    while (sp < top && VirtualQuery((const void*)(uintptr_t)sp, &m, sizeof m)) {
        if (m.State == MEM_COMMIT && !(m.Protect & (PAGE_GUARD | PAGE_NOACCESS))) return sp;
        sp = (DWORD64)(uintptr_t)m.BaseAddress + m.RegionSize;
    }
    return top;
}

/* Whether a thread in the list ended without leaving it, as by C's `ExitThread`: then none of its
 * memory can be read. */
static int is_over(const cx_thread_rec* t) { return t->os && WaitForSingleObject((HANDLE)t->os, 0) == WAIT_OBJECT_0; }

/* Reads one thread, by `limit`. It's stopped only with the list's lock held, so it can't end while
 * it is, and the program can't: see `cx_looks_end`. */
static void look_thread(cx_look* s, cx_u64 limit) {
    CONTEXT c;
    DWORD64 sp = 0, top = 0;
    int got = 0, room = copy_ready((cx_usize)256 << 10);
    int again = 0;
    for (int turn = 0; room && turn < 3 && !got; turn++) {
        cx_usize want = 0;
        cx_u64 now = cx_clock_ns();
        if (now >= limit || !cx_threads_lock(limit - now)) break;
        const cx_thread_rec* t = s->of;
        if (look_ended(s) || cx_looks_over || is_over(t)) {
            cx_threads_unlock();
            __atomic_store_n(&s->step, LOOK_ENDED, __ATOMIC_RELEASE);
            return;
        }
        HANDLE h = (HANDLE)t->os;
        s->cpu_ns = cpu_of(h);
        if (SuspendThread(h) == (DWORD)-1) {
            DWORD error = GetLastError();
            cx_threads_unlock();
            snprintf(s->state, sizeof s->state, "the system wouldn't stop it, error %lu", (unsigned long)error);
            break;
        }
        /* From here until ResumeThread, nothing that takes a lock. */
        memset(&c, 0, sizeof c);
        c.ContextFlags = CONTEXT_FULL;
        BOOL read = GetThreadContext(h, &c);
        DWORD error = read ? 0 : GetLastError();
        if (read) {
            sp = CONTEXT_SP(&c) & ~(DWORD64)7;
            top = t->high;
            if (sp >= t->low && sp < top) {
                want = (cx_usize)(top - sp);
                if (want <= copy_size) {
                    DWORD64 from = readable_from(sp, top);
                    memset(copy, 0, (size_t)(from - sp));
                    memcpy(copy + (from - sp), (const void*)(uintptr_t)from, (size_t)(top - from));
                    cx_thread_context(t, 1, &s->context);
                    name_of(s, t);
                    got = 1;
                }
            }
        }
        ResumeThread(h);
        cx_threads_unlock();
        /* At some moments Windows can't say where a thread is, and a little later it can. */
        if (error == ERROR_GEN_FAILURE && again < 20) {
            again++;
            turn--;
            Sleep(again < 10 ? 0 : 1);
            continue;
        }
        if (!read) {
            snprintf(s->state, sizeof s->state, "its registers couldn't be read, error %lu", (unsigned long)error);
            break;
        }
        if (got) break;
        /* On a stack that isn't its own, such as a fiber's: only where it is. */
        if (!want) {
            s->frames[s->n++] = (void*)(uintptr_t)(CONTEXT_PC(&c) + 1);
            s->read = 1;
            break;
        }
        room = copy_ready(want + ((cx_usize)64 << 10));
    }
    if (got) {
        s->read = 1;
        /* A bad memory access in the walk comes back to the first line, as if it returned again. */
        volatile int walked = 0;
        CONTEXT back;
        RtlCaptureContext(&back);
        if (!walked) {
            walked = 1;
            cx_fault_to = &back;
            walk_copy(s, &c, sp, top);
        }
        cx_fault_to = NULL;
    }
    if (!s->read && !s->state[0]) snprintf(s->state, sizeof s->state, room ? "there wasn't the time" : "there wasn't the memory to copy its stack");
    __atomic_store_n(&s->step, LOOK_DONE, __ATOMIC_RELEASE);
}

#ifdef CX_STATICLIB
/* A program has a handler for this from its start (calx_rt.c). A library's host may not, and the
 * library may be unloaded, so it has one while a look runs. Adding it takes the process heap's lock,
 * which a look in a program doesn't. */
static LONG WINAPI look_fault(EXCEPTION_POINTERS* e) {
    if (!cx_fault_to || e->ExceptionRecord->ExceptionCode != EXCEPTION_ACCESS_VIOLATION) return EXCEPTION_CONTINUE_SEARCH;
    *e->ContextRecord = *(CONTEXT*)cx_fault_to;
    cx_fault_to = NULL;
    return EXCEPTION_CONTINUE_EXECUTION;
}
#endif

#else

/* A signal that looks handle while they run, and what handled it before. */
typedef struct {
    int sig;
    void (*mine)(int sig, siginfo_t* info, void* context);
    int flags;
    int in; /* whether it's still in after a look, under another look's */
    struct sigaction was;
} handler;

static int is_mine(const handler* h, const struct sigaction* a) { return (a->sa_flags & SA_SIGINFO) && a->sa_sigaction == h->mine; }

/* A library with a runtime of its own has its own copy of all this, and its looks use the same signals.
 * So that each knows the other's handlers they are marked, by the signals they block while they run:
 * these. */
static const int marks[] = {SIGURG, SIGTTIN, SIGTTOU, SIGWINCH};

static int is_others(const handler* h, const struct sigaction* a) {
    if (!(a->sa_flags & SA_SIGINFO) || is_mine(h, a)) return 0;
    for (int sig = 1; sig < 32; sig++) {
        int marked = 0;
        for (size_t i = 0; i < sizeof marks / sizeof marks[0]; i++) marked |= marks[i] == sig;
        if ((sigismember(&a->sa_mask, sig) == 1) != marked) return 0;
    }
    return 1;
}

#ifdef __APPLE__
/* Linux sets a handler and gives the one from before in one step. macOS does it in several, with no
 * lock (setsigvec in xnu's bsd/kern/kern_sig.c). Of two threads at it at once, one can be told of a
 * handler that's gone by then, and put that back over the other's. And with one taking its handler out
 * while the other puts its own in, the system can go on ignoring the signal with that one in. So looks
 * take turns at it. The runtimes in a process share nothing of Calx's, but they do share C's stdin,
 * whose lock is what they take. A thread that waits for input with C's functions holds it for as long
 * as that takes, so a look doesn't wait for it for long. */
static int has_turn;

static void turn_start(void) {
    cx_u64 until = cx_clock_ns() + 10000000;
    while (!(has_turn = ftrylockfile(stdin) == 0) && cx_clock_ns() < until) nap(20000);
}

static void turn_end(void) {
    if (has_turn) funlockfile(stdin);
}
#else
static void turn_start(void) {}
static void turn_end(void) {}
#endif

/* What handles the signal now, in `*now`, once that isn't another look's, or by `limit`: then 0. Either
 * way it's this look's turn to change that, which the caller ends. */
static int others_out(const handler* h, struct sigaction* now, cx_u64 limit) {
    for (;;) {
        turn_start();
        sigaction(h->sig, NULL, now);
        if (!is_others(h, now)) return 1;
        if (cx_clock_ns() >= limit) return 0;
        turn_end();
        nap(100000);
    }
}

/* Two looks' handlers come out in the turn they went in, last first, or the first would be put back
 * after its look. So a look gives another's a moment to come out, then goes in over it, and comes
 * out once none is over its own. */
static void handler_in(handler* h) {
    struct sigaction mine, now;
    int others = !others_out(h, &now, cx_clock_ns() + 10000000);
    /* It's under the other's, which passes on what isn't its own. */
    if (others && h->in) {
        turn_end();
        return;
    }
    memset(&mine, 0, sizeof mine);
    mine.sa_sigaction = h->mine;
    mine.sa_flags = SA_SIGINFO | SA_ONSTACK | h->flags;
    sigemptyset(&mine.sa_mask);
    for (size_t i = 0; i < sizeof marks / sizeof marks[0]; i++) sigaddset(&mine.sa_mask, marks[i]);
    if (!is_mine(h, &now)) h->was = now;
    h->in = 1;
    sigaction(h->sig, &mine, &now);
    /* One that came in between. */
    if (!is_mine(h, &now)) h->was = now;
    turn_end();
}

/* Puts back what was there, unless the process has given the signal another handler since. */
static void handler_out(handler* h, cx_u64 limit) {
    struct sigaction now;
    while (others_out(h, &now, limit)) {
        h->in = 0;
        if (!is_mine(h, &now)) break;
        sigaction(h->sig, &h->was, &now);
        if (is_mine(h, &now)) break;
        /* Another's came in between: it goes back over this one. */
        h->in = 1;
        sigaction(h->sig, &now, NULL);
        turn_end();
    }
    turn_end();
}

/* A signal that isn't a look's: to the handler from before, or 0 if there was none. */
static int pass_on(const handler* h, siginfo_t* info, void* context) {
    const struct sigaction* was = &h->was;
    if (was->sa_flags & SA_SIGINFO) {
        if (!was->sa_sigaction) return 0;
        was->sa_sigaction(h->sig, info, context);
        return 1;
    }
    if (was->sa_handler == SIG_DFL || was->sa_handler == SIG_IGN) return 0;
    was->sa_handler(h->sig);
    return 1;
}

#ifdef CX_STATICLIB
/* The numbers of the threads in the list. A library's handler can run on any of its host's threads, and
 * on one that has never been in the library, the first use of a thread-local calls malloc, which a
 * handler can't. So this is what tells it whether the thread is the library's. */
typedef struct {
    cx_usize n, room;
    cx_u64 id[];
} id_list;
static id_list* ids;      /* what handlers read */
static id_list* ids_next; /* what the next look writes. One that's too small is left, since a handler may be reading it. */

/* With the list's lock. */
static void ids_of_list(void) {
    cx_usize n = 0;
    for (cx_thread_rec* t = cx_threads_first(); t; t = t->next) n++;
    if (!ids_next || ids_next->room < n) {
        ids_next = (id_list*)pages_take(sizeof(id_list) + 2 * n * sizeof(cx_u64));
        if (!ids_next) return;
        ids_next->room = 2 * n;
    }
    n = 0;
    for (cx_thread_rec* t = cx_threads_first(); t; t = t->next) ids_next->id[n++] = t->id;
    ids_next->n = n;
    ids_next = __atomic_exchange_n(&ids, ids_next, __ATOMIC_ACQ_REL);
}

static int on_own_thread(void) {
    const id_list* l = __atomic_load_n(&ids, __ATOMIC_ACQUIRE);
    cx_u64 me = cx_stacks_id();
    for (cx_usize i = 0; l && i < l->n && i < l->room; i++) {
        if (l->id[i] == me) return 1;
    }
    return 0;
}
#else
static int on_own_thread(void) { return 1; }
#endif

static cx_u64 time_ns(const struct timespec* t) { return (cx_u64)t->tv_sec * 1000000000ull + (cx_u64)t->tv_nsec; }

static void look_handler(int sig, siginfo_t* info, void* context);
static handler urgent = {.sig = SIGURG, .mine = look_handler, .flags = SA_RESTART};

#ifdef __APPLE__
/* Marks a call that may not be one, which `settle_link` sees to. No address has it. */
#define MAYBE (1ull << 63)

/* macOS keeps a frame pointer in every function, and `backtrace` reads only a thread's own stack,
 * not from the signal's, so the frames are walked here, each checked to be in the stack. An
 * address in a system library can carry a signature in its top bits. */
static void walk_frames(cx_look* s, const cx_thread_rec* t, void* context) {
#define PLAIN(p) ((p) & 0x00007FFFFFFFFFFFull)
    ucontext_t* u = (ucontext_t*)context;
#if defined(__aarch64__)
#ifdef __darwin_arm_thread_state64_get_fp
    uintptr_t fp = (uintptr_t)__darwin_arm_thread_state64_get_fp(u->uc_mcontext->__ss);
    uintptr_t sp = (uintptr_t)__darwin_arm_thread_state64_get_sp(u->uc_mcontext->__ss);
    uintptr_t link = PLAIN((uintptr_t)__darwin_arm_thread_state64_get_lr(u->uc_mcontext->__ss));
#else
    uintptr_t fp = (uintptr_t)u->uc_mcontext->__ss.__fp;
    uintptr_t sp = (uintptr_t)u->uc_mcontext->__ss.__sp;
    uintptr_t link = PLAIN((uintptr_t)u->uc_mcontext->__ss.__lr);
#endif
#else
    uintptr_t fp = (uintptr_t)u->uc_mcontext->__ss.__rbp;
    uintptr_t sp = (uintptr_t)u->uc_mcontext->__ss.__rsp;
#endif
    s->frames[s->n++] = (void*)(PLAIN(cx_signal_pc(context)) + 1);
#if defined(__aarch64__)
    if (link) s->frames[s->n++] = (void*)(link | MAYBE);
#endif
    /* Below the stack pointer there may be no memory yet. */
    while (sp >= t->low && fp >= sp && fp <= t->high - 16 && fp % sizeof(void*) == 0) {
        uintptr_t next = ((uintptr_t*)fp)[0], to = PLAIN(((uintptr_t*)fp)[1]);
        if (!to) break;
        if (s->n == LOOK_FRAMES) {
            s->more = 1;
            break;
        }
        s->frames[s->n++] = (void*)to;
        if (next <= fp) break;
        fp = next;
    }
#undef PLAIN
}

/* A function that calls no other has no frame, and what called it is only in the link register. A
 * function that has called one has a place of its own there, from that call. The nearest names tell
 * the two apart, and dladdr, which gives them, takes a lock that what's stuck may have, so that's
 * done as the calls are shown. */
static cx_usize settle_link(cx_u64* calls, cx_usize n) {
    if (n < 2 || !(calls[1] & MAYBE)) return n;
    calls[1] &= ~MAYBE;
    Dl_info at, from;
    int leaf = (n < 3 || calls[2] != calls[1]) && dladdr((const void*)(uintptr_t)(calls[0] - 1), &at) &&
               dladdr((const void*)(uintptr_t)(calls[1] - 1), &from) && at.dli_saddr != from.dli_saddr;
    if (leaf) return n;
    memmove(calls + 1, calls + 2, (n - 2) * sizeof *calls);
    return n - 1;
}
#else
#define WALK_FRAMES (LOOK_FRAMES + OWN_FRAMES)

/* The unwinder reads the stack by the tables every function has, and the handler's own frames come
 * first, up to `pc`, where the signal's context says the thread was. If the tables are wrong for
 * there, it can read memory that isn't there: then what it had found so far is kept. Gives how
 * many it found, from `pc` out, which is one if it found no more. */
static int walk_from(cx_look* s, uintptr_t pc) {
    memset(s->frames, 0, sizeof s->frames);
    sigjmp_buf back;
    /* With the signal mask: a second bad access with the first's signal still blocked ends the process. */
    if (sigsetjmp(back, 1) == 0) {
        cx_fault_to = &back;
        backtrace(s->frames, WALK_FRAMES);
    }
    cx_fault_to = NULL;
    int n = 0, from = 0;
    while (n < WALK_FRAMES && s->frames[n]) n++;
    while (from < n && s->frames[from] != (void*)pc) from++;
    if (from == n) {
        s->frames[0] = (void*)pc;
        return 1;
    }
    s->more = n == WALK_FRAMES;
    memmove(s->frames, s->frames + from, (size_t)(n - from) * sizeof *s->frames);
    return n - from;
}

/* The same from the call that returns to `to`, with the thread's own place, whose function has no
 * tables, before it. One if that call isn't known either. The context has to say `to - 1`, which is in
 * the call: at `to` itself, the tables can be for the function's end already, or for the next one. */
static int walk_after(cx_look* s, uintptr_t to) {
    int n = walk_from(s, to - 1);
    if (n == 1) return 1;
    if (n == WALK_FRAMES) n--;
    memmove(s->frames + 1, s->frames, (size_t)n * sizeof *s->frames);
    s->frames[1] = (void*)to;
    return n + 1;
}

/* A return address without the signature that Arm's processors can keep in its top bits. */
static uintptr_t unsigned_return(uintptr_t to) {
#if defined(__aarch64__)
    __asm__("mov x30, %0\n\thint #7\n\tmov %0, x30" : "+r"(to) : : "x30");
#endif
    return to;
}

#if defined(__arm__)
/* Whether `to` is where a call in this program returns to: after an instruction that calls. The
 * program is static, so all its code is between the two. */
extern const char __executable_start[], etext[];
static int after_call(uintptr_t to) {
    if (to % 4 || to < (uintptr_t)__executable_start + 4 || to > (uintptr_t)etext) return 0;
    uint32_t op = ((const uint32_t*)to)[-1];
    return (op & 0x0F000000) == 0x0B000000 || (op & 0x0FFFFFF0) == 0x012FFF30; /* bl, or blx of a register */
}

/* Whether a function's frame pointer can be `fp`: it's in the stack from `low` on, and points at
 * another, or at the outermost's, with where a call returns to after. */
static int is_frame(uintptr_t fp, uintptr_t low, uintptr_t high) {
    if (fp < low || fp > high - 8 || fp % 4) return 0;
    uintptr_t next = ((const uintptr_t*)fp)[0], to = ((const uintptr_t*)fp)[1];
    return after_call(to) && (next == 0 || (next > fp && next < high));
}

/* By the frame pointers the build keeps. musl's functions have none, and may use the register for
 * something else, but one that does keeps what was in it on the stack first, with where it returns
 * to after, as a frame is. So for a thread stopped in one, the nearest such pair is the program's
 * function that called it. */
static void walk_frames(cx_look* s, const cx_thread_rec* t, void* context) {
    const mcontext_t* m = &((ucontext_t*)context)->uc_mcontext;
    uintptr_t sp = (uintptr_t)m->arm_sp & ~(uintptr_t)3, fp = (uintptr_t)m->arm_fp;
    int n = 0, known = is_frame(fp, sp, t->high);
    s->frames[n++] = (void*)(cx_signal_pc(context) + 1);
    if (sp >= t->low) {
        for (uintptr_t at = sp, end = known ? fp : t->high - 8; at < end; at += 4) {
            uintptr_t to = ((const uintptr_t*)at)[1], next = ((const uintptr_t*)at)[0];
            if ((known ? next == fp : is_frame(next, at + 8, t->high)) && after_call(to)) {
                s->frames[n++] = (void*)to;
                fp = next;
                known = 1;
                break;
            }
        }
    }
    if (known) n += cx_walk_frames((const uintptr_t*)fp, t->low, t->high, s->frames + n, LOOK_FRAMES + 1 - n);
    s->more = n > LOOK_FRAMES;
    s->n = (cx_u32)(n < LOOK_FRAMES ? n : LOOK_FRAMES);
}
#else
static void walk_frames(cx_look* s, const cx_thread_rec* t, void* context) {
    uintptr_t pc = cx_signal_pc(context);
    int n = walk_from(s, pc);
    mcontext_t* m = &((ucontext_t*)context)->uc_mcontext;
#if defined(__x86_64__)
    greg_t *at = &m->gregs[REG_RIP], *sp = &m->gregs[REG_RSP], *fp = &m->gregs[REG_RBP];
#else
    unsigned long long *at = &m->pc, *sp = &m->sp, *fp = &m->regs[29];
#endif
    /* The unwinder takes the registers from the signal's context, so to start somewhere else they're
     * changed there, and put back before the thread goes on. */
    const uintptr_t low = (uintptr_t)*sp, frame = (uintptr_t)*fp;
#define GO_ON(to, stack)                 \
    do {                                 \
        *at = (__typeof__(*at))((to)-1); \
        *sp = (__typeof__(*sp))(stack);  \
        n = walk_after(s, to);           \
    } while (0)
    if (n == 1) {
        /* The linker's jumps to libraries' functions have no tables. Nothing is on the stack there but
         * where the call returns to, so the walk goes on from that. */
#if defined(__x86_64__)
        uintptr_t to = low >= t->low && low <= t->high - 8 && low % 8 == 0 ? *(uintptr_t*)low : 0;
        if (to) GO_ON(to, low + 8);
#else
        uintptr_t to = unsigned_return((uintptr_t)m->regs[30]);
        if (to) GO_ON(to, low);
#endif
    }
    /* Nor has what the kernel puts in every process for clock_gettime on Arm, where one function calls
     * another. Code that has none keeps a frame pointer: a function's points to its caller's, with
     * where it returns to after. */
    for (int i = 0; n == 1 && i < 4; i++) {
        uintptr_t f = (uintptr_t)*fp;
        if (f < low || f > t->high - 16 || f % 8 != 0) break;
        uintptr_t to = unsigned_return(((uintptr_t*)f)[1]);
        if (!to) break;
        *fp = (__typeof__(*fp))((uintptr_t*)f)[0];
#if defined(__x86_64__)
        GO_ON(to, f + 16);
#else
        /* A frame is at the bottom of what its function keeps on the stack. */
        GO_ON(to, (uintptr_t)*fp);
#endif
    }
#undef GO_ON
    *at = (__typeof__(*at))pc;
    *sp = (__typeof__(*sp))low;
    *fp = (__typeof__(*fp))frame;
    if (n > LOOK_FRAMES) s->more = 1;
    s->n = (cx_u32)(n < LOOK_FRAMES ? n : LOOK_FRAMES);
    s->frames[0] = (void*)(pc + 1);
}
#endif
#endif

/* On the thread that's looked at, in the middle of anything, so only what a signal handler can do. */
#if defined(__linux__) && defined(__aarch64__)
int cx_thread_owns_exit(void);
#endif

static void look_handler(int sig, siginfo_t* info, void* context) {
    int e = errno;
    (void)sig;
    cx_thread_rec* t = on_own_thread() ? cx_thread_mine() : NULL;
    cx_look* s = t ? __atomic_load_n(&t->look, __ATOMIC_ACQUIRE) : NULL;
    int asked = LOOK_ASKED;
    if (s && __atomic_compare_exchange_n(&s->step, &asked, LOOK_TAKING, 0, __ATOMIC_ACQ_REL, __ATOMIC_ACQUIRE)) {
#if defined(__linux__) && defined(__aarch64__)
        /* libgcc's unwinder can stop on an illegal instruction when this signal
         * lands while the thread is ending the program. */
        if (cx_thread_owns_exit()) {
            __atomic_store_n(&s->step, LOOK_ENDED, __ATOMIC_RELEASE);
            errno = e;
            return;
        }
#endif
        struct timespec used;
        if (clock_gettime(CLOCK_THREAD_CPUTIME_ID, &used) == 0) s->cpu_ns = time_ns(&used);
        name_of(s, t);
        cx_thread_context(t, 1, &s->context);
        walk_frames(s, t, context);
        s->read = 1;
        __atomic_store_n(&s->step, LOOK_DONE, __ATOMIC_RELEASE);
    } else {
        pass_on(&urgent, info, context);
    }
    errno = e;
}

#ifdef __APPLE__
static int look_ask(const cx_thread_rec* t) { return pthread_kill((pthread_t)t->os, SIGURG) == 0; }

/* What the system says of a thread that doesn't answer. */
static void look_outside(cx_look* s) {
    static const char* const states[] = {"running", "stopped", "waiting", "waiting in the system for good", "halted"};
    thread_basic_info_data_t b;
    mach_msg_type_number_t n = THREAD_BASIC_INFO_COUNT;
    if (thread_info(s->port, THREAD_BASIC_INFO, (thread_info_t)&b, &n) != KERN_SUCCESS) return;
    if (b.run_state >= 1 && b.run_state <= 5) snprintf(s->state, sizeof s->state, "%s", states[b.run_state - 1]);
    s->cpu_ns = ((cx_u64)b.user_time.seconds + (cx_u64)b.system_time.seconds) * 1000000000ull +
                ((cx_u64)b.user_time.microseconds + (cx_u64)b.system_time.microseconds) * 1000ull;
}
#else
static int look_ask(const cx_thread_rec* t) { return syscall(SYS_tgkill, getpid(), (int)t->id, SIGURG) == 0; }

/* A small file in /proc, as text. */
static void proc_text(cx_u64 id, const char* file, char* out, size_t cap) {
    char path[64];
    out[0] = 0;
    snprintf(path, sizeof path, "/proc/self/task/%llu/%s", (unsigned long long)id, file);
    int fd = open(path, O_RDONLY | O_CLOEXEC);
    if (fd < 0) return;
    ssize_t n = read(fd, out, cap - 1);
    close(fd);
    out[n > 0 ? n : 0] = 0;
}

/* What the system says of a thread that doesn't answer: its state, D for one no signal can wake, the
 * function in the system it waits in, the system call it made, and its processor time, by the clock
 * clock_getcpuclockid makes of its number. */
static void look_outside(cx_look* s) {
    char stat[512], in[96], call[96];
    proc_text(s->id, "stat", stat, sizeof stat);
    proc_text(s->id, "wchan", in, sizeof in);
    proc_text(s->id, "syscall", call, sizeof call);
    /* `NUMBER (NAME) STATE ...`, where the name can hold anything. */
    const char* p = strrchr(stat, ')');
    char state = p && p[1] == ' ' ? p[2] : '?';
    size_t n = (size_t)snprintf(s->state, sizeof s->state, "state %c", state);
    if (in[0] && strcmp(in, "0") != 0) n += (size_t)snprintf(s->state + n, sizeof s->state - n, " in %s", in);
    if (call[0] >= '0' && call[0] <= '9') snprintf(s->state + n, sizeof s->state - n, ", system call %d", atoi(call));
    struct timespec used;
    clockid_t clock = (clockid_t)((~(unsigned)s->id << 3) | 6);
    if (clock_gettime(clock, &used) == 0) s->cpu_ns = time_ns(&used);
}

#ifdef CX_STATICLIB
/* A program has a handler for a bad memory access in a walk from its start (calx_rt.c). A library's
 * host has its own, or none, so the library has one while a look runs. */
static void look_fault(int sig, siginfo_t* info, void* context);
static handler faults[2] = {{.sig = SIGSEGV, .mine = look_fault}, {.sig = SIGBUS, .mine = look_fault}};

static void look_fault(int sig, siginfo_t* info, void* context) {
    if (info->si_code > 0 && on_own_thread() && cx_fault_to) {
        sigjmp_buf* to = (sigjmp_buf*)cx_fault_to;
        cx_fault_to = NULL;
        siglongjmp(*to, 1);
    }
    const handler* h = &faults[sig == SIGBUS];
    if (pass_on(h, info, context)) return;
    /* What faulted runs again, and the system ends the program as it would have. */
    sigaction(sig, &h->was, NULL);
    if (info->si_code <= 0) raise(sig);
}
#endif
#endif
#endif

/* --- a look -------------------------------------------------------------------------------- */

static int prepared, prepare_lock;

#ifndef CX_STATICLIB
static void make_exit_threads(void);
#endif

/* What the first look would do, done while the program is well: the unwinder, which `backtrace`
 * loads the first time, taking the heap's lock and the loader's, and the threads that end it. */
void cx_stacks_prepare(void) {
    if (__atomic_load_n(&prepared, __ATOMIC_ACQUIRE)) return;
    while (__atomic_exchange_n(&prepare_lock, 1, __ATOMIC_ACQUIRE)) nap(1000000);
    if (!__atomic_load_n(&prepared, __ATOMIC_RELAXED)) {
        cx_test_dirty();
#if defined(_WIN32)
        copy_ready((cx_usize)256 << 10);
#elif !defined(__APPLE__)
        void* frames[4];
        backtrace(frames, 4);
#endif
        __atomic_store_n(&cx_look_thread_ends, look_thread_ends, __ATOMIC_RELEASE);
#ifndef CX_STATICLIB
#ifdef _WIN32
        /* As `main` returns or C code calls `exit`. A library's host has no thread in the list. */
        atexit(cx_looks_end);
#endif
        make_exit_threads();
#endif
        __atomic_store_n(&prepared, 1, __ATOMIC_RELEASE);
    }
    __atomic_store_n(&prepare_lock, 0, __ATOMIC_RELEASE);
}

/* Whether the look is at `t`: every thread but this one, or the one numbered `only`. */
static int wanted(const cx_thread_rec* t, cx_u64 only) { return !t->hidden && t != cx_thread_mine() && (!only || t->id == only); }

/* One look at a time has what follows, and the copy of a stack on Windows. */
static int look_lock;

static int look_begin(cx_u64 limit) {
    while (__atomic_exchange_n(&look_lock, 1, __ATOMIC_ACQUIRE)) {
        if (cx_clock_ns() >= limit) return 0;
        nap(100000);
    }
    return 1;
}

static void look_end(void) { __atomic_store_n(&look_lock, 0, __ATOMIC_RELEASE); }

#ifndef _WIN32
/* Asks the threads that haven't answered once more. */
static void look_ask_again(void) {
    if (!cx_threads_lock(1000000)) return;
    for (cx_thread_rec* t = cx_threads_first(); t; t = t->next) {
        if (t->look && __atomic_load_n(&t->look->step, __ATOMIC_ACQUIRE) == LOOK_ASKED) look_ask(t);
    }
    cx_threads_unlock();
}

/* Waits for the `n` threads asked, until `limit`, and sees to those that haven't answered. Gives
 * whether one is still reading its stack. They're asked again now and then, since a signal can be
 * lost: another runtime's look that ends as this one's begins can have the handler from before both
 * in for a moment (`handler_out`), and the system drops a SIGURG nothing handles. One too many does
 * no harm, and a thread that has one waiting doesn't get a second. */
static int look_wait(cx_look** asked, cx_usize n, cx_u64 limit) {
    int reading = 0;
    cx_u64 gap = 10000000, again = cx_clock_ns() + gap;
    for (cx_u64 wait = 20000;; wait = wait < 1000000 ? wait * 2 : wait) {
        int left = 0;
        for (cx_usize i = 0; i < n && !left; i++) {
            int step = __atomic_load_n(&asked[i]->step, __ATOMIC_ACQUIRE);
            left = step == LOOK_ASKED || step == LOOK_TAKING;
        }
        cx_u64 at = cx_clock_ns();
        if (!left || at >= limit) break;
        if (at >= again) {
            look_ask_again();
            gap *= 2;
            again = at + gap;
        }
        nap(wait < limit - at ? wait : limit - at);
    }
    for (cx_usize i = 0; i < n; i++) {
        cx_look* s = asked[i];
        int step = LOOK_ASKED;
        if (__atomic_compare_exchange_n(&s->step, &step, LOOK_TAKING, 0, __ATOMIC_ACQ_REL, __ATOMIC_ACQUIRE)) {
            look_outside(s);
            /* If it has ended since, that may have been another thread's of the same number. */
            __atomic_store_n(&s->step, look_ended(s) ? LOOK_ENDED : LOOK_DONE, __ATOMIC_RELEASE);
        } else if (step == LOOK_TAKING) {
            reading = 1;
        }
    }
    return reading;
}
#endif

/* Looks at every other thread, or at the one numbered `only`, within `ns` nanoseconds. Null if there's
 * none, or if another look went on all that time. */
cx_u8* cx_stacks_look(cx_u64 only, cx_u64 ns) {
    cx_u64 start = cx_clock_ns(), limit = start + ns < start ? ~(cx_u64)0 : start + ns;
    cx_stacks_prepare();
    if (!look_begin(limit)) return NULL;
    cx_usize n = 0, room = 0;
    cx_look** asked = NULL;
#if defined(_WIN32) && defined(CX_STATICLIB)
    void* fault = AddVectoredExceptionHandler(1, look_fault);
#elif !defined(_WIN32)
#if defined(CX_STATICLIB) && !defined(__APPLE__)
    handler_in(&faults[0]);
    handler_in(&faults[1]);
#endif
    handler_in(&urgent);
#endif
    cx_u64 now = cx_clock_ns();
    if (cx_threads_lock(now < limit ? limit - now : 0)) {
#if defined(CX_STATICLIB) && !defined(_WIN32)
        ids_of_list();
#endif
        for (cx_thread_rec* t = cx_threads_first(); t; t = t->next) room += (cx_usize)wanted(t, only);
        if (room) asked = (cx_look**)pages_take(room * sizeof *asked);
        for (cx_thread_rec* t = asked ? cx_threads_first() : NULL; t; t = t->next) {
            if (!wanted(t, only)) continue;
#ifdef _WIN32
            if (is_over(t)) continue;
#endif
            cx_look* s = look_start(t);
            if (!s) continue;
            asked[n++] = s;
#ifndef _WIN32
            if (__atomic_load_n(&s->step, __ATOMIC_ACQUIRE) == LOOK_ASKED && !look_ask(t)) __atomic_store_n(&s->step, LOOK_ENDED, __ATOMIC_RELEASE);
#endif
        }
        cx_threads_unlock();
    }
#ifdef _WIN32
    for (cx_usize i = 0; i < n; i++) look_thread(asked[i], limit);
#else
    int reading = look_wait(asked, n, limit);
    cx_u64 out_by = cx_clock_ns() + 100000000;
    if (out_by < limit) out_by = limit;
    handler_out(&urgent, out_by);
#if defined(CX_STATICLIB) && !defined(__APPLE__)
    /* Or the next look does. */
    if (!reading) {
        handler_out(&faults[0], out_by);
        handler_out(&faults[1], out_by);
    }
#else
    (void)reading;
#endif
#endif
#if defined(_WIN32) && defined(CX_STATICLIB)
    if (fault) RemoveVectoredExceptionHandler(fault);
#endif
    look_set* set = NULL;
    cx_usize bytes = sizeof(look_set) + n * sizeof(cx_look);
    if (n) set = (look_set*)pages_take(bytes);
    if (set) set->bytes = bytes;
    for (cx_usize i = 0; i < n; i++) {
        cx_look* s = asked[i];
        int step = __atomic_load_n(&s->step, __ATOMIC_ACQUIRE);
        if (set && step != LOOK_ENDED) {
            cx_look* to = &set->looks[set->n++];
            if (step == LOOK_DONE) {
                *to = *s;
            } else {
                /* Its handler is in the middle of it. */
                to->id = s->id;
                memcpy(to->name, s->name, sizeof to->name);
                snprintf(to->state, sizeof to->state, "there wasn't the time");
            }
        }
        int look = OF_LOOK;
        if (!__atomic_compare_exchange_n(&s->owner, &look, OF_THREAD, 0, __ATOMIC_ACQ_REL, __ATOMIC_ACQUIRE)) look_give(s);
    }
    if (asked) pages_give(asked, room * sizeof *asked);
    look_end();
    if (set && !set->n) {
        pages_give(set, bytes);
        set = NULL;
    }
    return (cx_u8*)set;
}

/* The `n` calls of a stack without what turns out not to be one, `n` or fewer. */
cx_usize cx_stacks_settle(cx_u64* calls, cx_usize n) {
#ifdef __APPLE__
    return settle_link(calls, n);
#else
    (void)calls;
    return n;
#endif
}

#define SET(p) ((const look_set*)(const void*)(p))

void cx_stacks_free(cx_u8* set) { pages_give(set, SET(set)->bytes); }
cx_usize cx_stacks_count(const cx_u8* set) { return SET(set)->n; }

/* Declared by std/stacks.calx: a number of the `i`th thread's, by `which`: 0 the system's for it, 1
 * its processor time, 2 whether its calls were read, 3 how many there are, 4 whether it had more, 5
 * its frames of context, 6 how many more of those it had. */
cx_u64 cx_stacks_number(const cx_u8* set, cx_usize i, cx_u32 which) {
    const cx_look* s = &SET(set)->looks[i];
    switch (which) {
    case 0: return s->id;
    case 1: return s->cpu_ns;
    case 2: return (cx_u64)s->read;
    case 3: return s->n;
    case 4: return (cx_u64)s->more;
    case 5: return s->context.n;
    default: return s->context.more;
    }
}

cx_u64 cx_stacks_call(const cx_u8* set, cx_usize i, cx_usize k) { return (cx_u64)(uintptr_t)SET(set)->looks[i].frames[k]; }

/* Its name (0), or what the system says of it if its calls weren't read (1). */
const cx_u8* cx_stacks_text(const cx_u8* set, cx_usize i, cx_u32 which) {
    return (const cx_u8*)(which ? SET(set)->looks[i].state : SET(set)->looks[i].name);
}
cx_usize cx_stacks_text_len(const cx_u8* set, cx_usize i, cx_u32 which) { return strlen((const char*)cx_stacks_text(set, i, which)); }

/* The `k`th frame of its context, the innermost first. */
const cx_u8* cx_stacks_context_text(const cx_u8* set, cx_usize i, cx_usize k) { return SET(set)->looks[i].context.f[k].text; }
cx_usize cx_stacks_context_len(const cx_u8* set, cx_usize i, cx_usize k) { return SET(set)->looks[i].context.f[k].len; }
cx_u32 cx_stacks_context_values(const cx_u8* set, cx_usize i, cx_usize k) { return SET(set)->looks[i].context.f[k].values; }
cx_i64 cx_stacks_context_value(const cx_u8* set, cx_usize i, cx_usize k, cx_u32 j) { return SET(set)->looks[i].context.f[k].value[j]; }

/* This thread's number, as `top -H`, debuggers and `cx_stacks_look` know it. */
cx_u64 cx_stacks_id(void) {
#if defined(_WIN32)
    return GetCurrentThreadId();
#elif defined(__APPLE__)
    uint64_t id = 0;
    pthread_threadid_np(NULL, &id);
    return id;
#else
    return (cx_u64)syscall(SYS_gettid);
#endif
}

/* --- naming ---------------------------------------------------------------------------------- */

/* The lines of each of several stacks. */
typedef struct {
    cx_usize n;
    struct {
        char* p;
        cx_usize len, room;
    } text[];
} name_set;

static void add_text(void* to, cx_usize stack, const char* line) {
    name_set* s = (name_set*)to;
    cx_usize n = strlen(line);
    if (s->text[stack].len + n > s->text[stack].room) {
        cx_usize room = 2 * (s->text[stack].len + n) + 256;
        char* p = (char*)realloc(s->text[stack].p, room);
        if (!p) return;
        s->text[stack].p = p;
        s->text[stack].room = room;
    }
    memcpy(s->text[stack].p + s->text[stack].len, line, n);
    s->text[stack].len += n;
}

/* Declared by std/stacks.calx: the lines of `n` stacks, `counts[i]` calls each, all in `calls`. */
cx_u8* cx_stacks_names(const cx_u64* calls, const cx_u32* counts, cx_usize n) {
    name_set* s = (name_set*)calloc(1, sizeof *s + n * sizeof s->text[0]);
    if (!s) return NULL;
    s->n = n;
#if __SIZEOF_POINTER__ == 8
    cx_trace_stacks(add_text, s, (void* const*)calls, counts, n);
#else
    /* A call is an address, which is half as wide here. */
    cx_usize all = 0;
    for (cx_usize i = 0; i < n; i++) all += counts[i];
    void** at = (void**)malloc((all + !all) * sizeof *at);
    if (!at) {
        free(s);
        return NULL;
    }
    for (cx_usize i = 0; i < all; i++) at[i] = (void*)(uintptr_t)calls[i];
    cx_trace_stacks(add_text, s, at, counts, n);
    free(at);
#endif
    return (cx_u8*)s;
}

const cx_u8* cx_stacks_names_text(const cx_u8* names, cx_usize i) {
    return (const cx_u8*)(names ? ((const name_set*)(const void*)names)->text[i].p : NULL);
}
cx_usize cx_stacks_names_len(const cx_u8* names, cx_usize i) { return names ? ((const name_set*)(const void*)names)->text[i].len : 0; }
void cx_stacks_names_free(cx_u8* names) {
    name_set* s = (name_set*)(void*)names;
    if (!s) return;
    for (cx_usize i = 0; i < s->n; i++) free(s->text[i].p);
    free(s);
}
/* Where the call that returns to `at` is, as `game+0x12f0`, in `out`'s `cap` bytes. Gives its length. */
cx_usize cx_stacks_place(cx_u64 at, cx_u8* out, cx_usize cap) {
    cx_trace_place((void*)(uintptr_t)at, (char*)out, cap);
    return strlen((char*)out);
}

/* --- ending the program ----------------------------------------------------------------------- */

/* Two threads that wait from the start for `cx_stacks_exit_in`. One counts the time and ends the
 * program, and does nothing else that could stop it. The other writes, since standard error may be
 * a pipe nothing reads any more, or a console that's paused, and gets a little while to. */

#ifndef CX_STATICLIB
static cx_u64 exit_at; /* by `now_ns` */
static cx_u32 exit_ms;
static cx_i32 exit_with;
static int exit_wrote; /* once the writer is done */
static int exit_up;    /* how many of the two run */
#define EXIT_WRITE_NS 2000000000ull

#ifdef _WIN32
static HANDLE exit_event, write_event;
static void poke(int writer) { SetEvent(writer ? write_event : exit_event); }
static void sleep_on(int writer) { WaitForSingleObject(writer ? write_event : exit_event, INFINITE); }
static int make_events(void) {
    exit_event = CreateEventW(NULL, TRUE, FALSE, NULL);
    write_event = CreateEventW(NULL, TRUE, FALSE, NULL);
    return exit_event && write_event;
}
#else
static pthread_mutex_t exit_lock = PTHREAD_MUTEX_INITIALIZER;
static pthread_cond_t exit_cond = PTHREAD_COND_INITIALIZER;
static int poked[2];
static void poke(int writer) {
    pthread_mutex_lock(&exit_lock);
    poked[writer] = 1;
    pthread_cond_broadcast(&exit_cond);
    pthread_mutex_unlock(&exit_lock);
}
static void sleep_on(int writer) {
    pthread_mutex_lock(&exit_lock);
    while (!poked[writer]) pthread_cond_wait(&exit_cond, &exit_lock);
    pthread_mutex_unlock(&exit_lock);
}
static int make_events(void) { return 1; }
#endif

static char written[8192];
static cx_usize written_len;

static void write_flush(void) {
#ifdef _WIN32
    DWORD w;
    if (written_len) WriteFile(GetStdHandle(STD_ERROR_HANDLE), written, (DWORD)written_len, &w, NULL);
#else
    for (cx_usize at = 0; at < written_len;) {
        ssize_t k = write(2, written + at, written_len - at);
        if (k < 0 && errno == EINTR) continue;
        if (k <= 0) break;
        at += (cx_usize)k;
    }
#endif
    written_len = 0;
}

static void write_text(const char* s) {
    cx_usize n = strlen(s);
    if (written_len + n > sizeof written) write_flush();
    if (n > sizeof written) n = sizeof written;
    memcpy(written + written_len, s, n);
    written_len += n;
}

/* The calls of each thread as the last look found them, unnamed: naming them may be what took so
 * long. */
static void write_stacks(void) {
    char line[192];
    snprintf(line, sizeof line, "calx: the program didn't end within %u ms\n", (unsigned)exit_ms);
    write_text(line);
    write_flush();
    if (!cx_threads_lock(200000000)) return;
    for (cx_thread_rec* t = cx_threads_first(); t; t = t->next) {
        const cx_look* s = t->look;
        if (!s || __atomic_load_n(&s->step, __ATOMIC_ACQUIRE) != LOOK_DONE) continue;
        snprintf(line, sizeof line, "thread %s:%s%s\n", s->name, s->read ? "" : " ", s->read ? "" : s->state);
        write_text(line);
        cx_ctx_lines(write_text, &s->context);
        cx_u64 calls[LOOK_FRAMES];
        memcpy(calls, s->frames, s->n * sizeof *calls);
        for (cx_usize i = 0, n = cx_stacks_settle(calls, s->n); i < n; i++) {
            char where[128];
            cx_trace_place((void*)(uintptr_t)calls[i], where, sizeof where);
            snprintf(line, sizeof line, "\tat %s\n", where);
            write_text(line);
        }
        if (s->more) write_text("\t... more\n");
    }
    write_flush();
}

#ifdef _WIN32
#define EXIT_THREAD(name) static DWORD WINAPI name(LPVOID unused)
#else
#define EXIT_THREAD(name) static void* name(void* unused)
#endif

EXIT_THREAD(exit_writer) {
    (void)unused;
    cx_thread_set_name((const cx_u8*)"exit writer", 11);
    /* The C library allocates what a thread needs to print as it first does. */
    char line[16];
    snprintf(line, sizeof line, "%u", (unsigned)exit_ms);
    __atomic_add_fetch(&exit_up, 1, __ATOMIC_ACQ_REL);
    sleep_on(1);
    write_stacks();
    cx_out_give_up();
    __atomic_store_n(&exit_wrote, 1, __ATOMIC_RELEASE);
    for (;;) nap(1000000000ull);
    return 0;
}

EXIT_THREAD(exit_timer) {
    (void)unused;
    cx_thread_set_name((const cx_u8*)"exit timer", 10);
    __atomic_add_fetch(&exit_up, 1, __ATOMIC_ACQ_REL);
    sleep_on(0);
    /* In short turns, since a later call can change the time. */
    for (;;) {
        cx_u64 now = cx_clock_ns(), at = __atomic_load_n(&exit_at, __ATOMIC_ACQUIRE);
        if (now >= at) break;
        nap(at - now < 50000000 ? at - now : 50000000);
    }
    poke(1);
    for (cx_u64 end = cx_clock_ns() + EXIT_WRITE_NS; !__atomic_load_n(&exit_wrote, __ATOMIC_ACQUIRE) && cx_clock_ns() < end;) nap(5000000);
    int status = __atomic_load_n(&exit_with, __ATOMIC_ACQUIRE);
#ifdef _WIN32
    TerminateProcess(GetCurrentProcess(), (UINT)status);
#endif
    _Exit(status);
    return 0;
}

static void make_exit_threads(void) {
    if (!make_events()) cx_panic_text("std.stacks", "can't make the events of the threads that end the program");
#ifdef _WIN32
    HANDLE a, b;
    if (cx_os_thread_hidden(&a, exit_timer, NULL) || cx_os_thread_hidden(&b, exit_writer, NULL)) {
        cx_panic_text("std.stacks", "can't start the threads that end the program");
    }
    CloseHandle(a);
    CloseHandle(b);
#else
    pthread_t a, b;
    if (cx_os_thread_hidden(&a, exit_timer, NULL) || cx_os_thread_hidden(&b, exit_writer, NULL)) {
        cx_panic_text("std.stacks", "can't start the threads that end the program");
    }
    pthread_detach(a);
    pthread_detach(b);
#endif
    /* A thread that starts takes the loader's lock and the heap's on Windows, so both must be past that
     * while the program is well. Where one of these is held already, they never will be. */
    for (cx_u64 end = cx_clock_ns() + 1000000000ull; __atomic_load_n(&exit_up, __ATOMIC_ACQUIRE) < 2 && cx_clock_ns() < end;) nap(100000);
}
#endif

/* Declared by std/stacks.calx: ends the program with `status` once `ms` milliseconds have gone by. */
void cx_stacks_exit_in(cx_u32 ms, cx_i32 status) {
#ifdef CX_STATICLIB
    (void)ms;
    (void)status;
    cx_panic_text("std.stacks", "a static library can't end its host's process, so it can't call `exit_in`");
#else
    cx_stacks_prepare();
    exit_ms = ms;
    __atomic_store_n(&exit_with, status, __ATOMIC_RELEASE);
    __atomic_store_n(&exit_at, cx_clock_ns() + (cx_u64)ms * 1000000ull, __ATOMIC_RELEASE);
    poke(0);
#endif
}
