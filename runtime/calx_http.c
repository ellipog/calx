/* HTTP and HTTPS requests behind std.http (D118), on the system's own client so that certificates
 * are checked as the system checks them: WinHTTP on Windows, URLSession on iOS, and libcurl on
 * Linux and macOS, loaded with dlopen when the first request starts, so a program that makes none
 * doesn't need it installed. Every macOS has it; on Linux it's a package.
 * Linked only into programs that call them.
 *
 * Each request runs off the program's thread, the way vanilla asks Mojang's session server on an
 * authenticator thread, so the program's loop goes on while it waits and asks `cx_http_done` when
 * to take the response: on Windows each on a thread of its own, and on Linux and macOS together on
 * one, on a libcurl multi handle, so they share connections as WinHTTP's session shares them.
 * Requests are slots in a table, named by an index and a generation, so a request whose response
 * was taken can't be taken again: the Calx side panics instead.
 *
 * Both clients are set up to send the same request: HTTP/1.1 unless HTTP/2 is asked for, no proxy
 * (as vanilla's dedicated server uses none), redirects followed up to as many as the caller gives,
 * 10 by default, but never from HTTPS to HTTP, no Accept or Accept-Encoding unless the caller adds
 * them, and a User-Agent of "Calx" unless the caller gives one. With 0 redirects none is followed,
 * and the response is the redirect itself (CLX-512). The timeout is for the whole request. The
 * response's header lines come back as UTF-8 "name:value\r\n", the value trimmed, its bytes read as
 * Latin-1 as Java reads them.
 *
 * HTTP/2 (CLX-383) is WinHTTP's on Windows 10 1607 and later, over TLS alone, and libcurl's where
 * it's built with nghttp2, as Debian's, Ubuntu's, Fedora's and macOS's are, over TLS or as h2c. A
 * connection is kept for the requests after it, and HTTP/2 ones to a host go over one at once.
 *
 * A stream (CLX-459) is a request whose body the program takes as it comes, under the request's
 * own lock, rather than whole at the end. Its timeout is for its headers, and it keeps at most
 * STREAM_KEEP bytes the program hasn't taken: WinHTTP's thread stops reading, and libcurl's
 * transfer pauses, until the program takes them. The program closes it whenever it likes, which
 * ends the transfer and closes its connection.
 *
 * WebSockets, behind std.http.websocket, are at the end of the file: on libcurl's connections on
 * Linux and macOS, on Network.framework's on iOS, and on Winsock and Schannel on Windows. */
#if defined(__linux__) && !defined(_GNU_SOURCE)
#define _GNU_SOURCE /* dladdr */
#endif
#include "calx_rt_internal.h"

#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#ifdef _WIN32
#define WIN32_LEAN_AND_MEAN
#include <winsock2.h>
#include <ws2tcpip.h>
#include <afunix.h>
#include <windows.h>
#include <bcrypt.h>
#include <wincrypt.h>
#include <winhttp.h>
#pragma comment(lib, "winhttp.lib")
#pragma comment(lib, "ws2_32.lib")
#pragma comment(lib, "bcrypt.lib")
#else
#include <dlfcn.h>
#include <errno.h>
#include <fcntl.h>
#include <poll.h>
#include <pthread.h>
#include <signal.h>
#include <stddef.h>
#include <sys/socket.h>
#include <sys/stat.h>
#include <sys/un.h>
#include <netinet/in.h>
#include <time.h>
#include <unistd.h>
#ifndef __APPLE__
#include <sys/random.h>
#endif
#endif
#ifdef CX_IOS
/* URLSession and Network.framework, for which this file is built as Objective-C (CLX-410). */
#import <Foundation/Foundation.h>
#import <Security/Security.h>
#include <Network/Network.h>
#endif
#include "calx_probe.h"

/* In calx_rt.c: starts a thread with the stack every thread of a program has (D135). */
#ifdef _WIN32
int cx_os_thread(HANDLE* thread, LPTHREAD_START_ROUTINE run, void* arg);
#else
int cx_os_thread(pthread_t* thread, void* (*run)(void*), void* arg);
#endif

/* Runs `init` once, before anything that needs it. */
static void once(cx_u32* state, void (*init)(void)) {
    if (__atomic_load_n(state, __ATOMIC_ACQUIRE) == 2) return;
    CX_PROBE_COUNT(LOCKS);
    cx_u32 idle = 0;
    if (__atomic_compare_exchange_n(state, &idle, 1, 0, __ATOMIC_ACQ_REL, __ATOMIC_ACQUIRE)) {
        init();
        __atomic_store_n(state, 2, __ATOMIC_RELEASE);
    } else {
        while (__atomic_load_n(state, __ATOMIC_ACQUIRE) != 2) {
            CX_PROBE_COUNT(WAITS);
        }
    }
}

/* Whether an IPv4 address in its 4 bytes, in network order, is public: none of IANA's
 * special-purpose ranges a server's request to an address its users give mustn't reach (CLX-694),
 * such as loopback, private networks, link-local, carrier-grade NAT, documentation, multicast and
 * reserved ones. */
static int public_v4(const cx_u8* b) {
    static const struct {
        cx_u32 net;
        int bits;
    } ranges[] = {{0x00000000u, 8},  {0x0A000000u, 8},  {0x64400000u, 10}, {0x7F000000u, 8},  {0xA9FE0000u, 16},
                  {0xAC100000u, 12}, {0xC0000000u, 24}, {0xC0000200u, 24}, {0xC0586300u, 24}, {0xC0A80000u, 16},
                  {0xC6120000u, 15}, {0xC6336400u, 24}, {0xCB007100u, 24}, {0xE0000000u, 4},  {0xF0000000u, 4}};
    cx_u32 a = (cx_u32)b[0] << 24 | (cx_u32)b[1] << 16 | (cx_u32)b[2] << 8 | (cx_u32)b[3];
    for (size_t i = 0; i < sizeof ranges / sizeof ranges[0]; i++) {
        cx_u32 mask = ~0u << (32 - ranges[i].bits);
        if ((a & mask) == ranges[i].net) return 0;
    }
    return 1;
}

/* Whether the first `bits` bits of the two IPv6 addresses are the same. */
static int v6_prefix(const cx_u8* a, const cx_u8* p, int bits) {
    int whole = bits / 8, rest = bits % 8;
    if (memcmp(a, p, (size_t)whole) != 0) return 0;
    if (!rest) return 1;
    cx_u8 mask = (cx_u8)(0xFF << (8 - rest));
    return (a[whole] & mask) == (p[whole] & mask);
}

/* Whether an IPv6 address in its 16 bytes is public. One that holds an IPv4 address, mapped
 * (::ffff:0:0/96), NAT64's (64:ff9b::/96) or 6to4's (2002::/16), is judged by that address. */
static int public_v6(const cx_u8* b) {
    enum { NOT_PUBLIC, MAPPED, IN_6TO4 };
    static const struct {
        cx_u8 p[16];
        int bits, kind;
    } ranges[] = {
        {{0}, 128, NOT_PUBLIC},
        {{0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 1}, 128, NOT_PUBLIC},
        {{0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0xFF, 0xFF}, 96, MAPPED},
        {{0x00, 0x64, 0xFF, 0x9B}, 96, MAPPED},
        {{0x00, 0x64, 0xFF, 0x9B, 0x00, 0x01}, 48, NOT_PUBLIC},
        {{0x01, 0x00}, 64, NOT_PUBLIC},
        {{0x20, 0x01, 0x0D, 0xB8}, 32, NOT_PUBLIC},
        {{0x20, 0x01}, 23, NOT_PUBLIC},
        {{0x20, 0x02}, 16, IN_6TO4},
        {{0xFC}, 7, NOT_PUBLIC},
        {{0xFE, 0x80}, 10, NOT_PUBLIC},
        {{0xFE, 0xC0}, 10, NOT_PUBLIC},
        {{0xFF}, 8, NOT_PUBLIC},
    };
    for (size_t i = 0; i < sizeof ranges / sizeof ranges[0]; i++) {
        if (!v6_prefix(b, ranges[i].p, ranges[i].bits)) continue;
        if (ranges[i].kind == MAPPED) return public_v4(b + 12);
        if (ranges[i].kind == IN_6TO4) return public_v4(b + 2);
        return 0;
    }
    return 1;
}

/* Whether a request with `public_only` may connect to the address: `family` 4 with 4 bytes, or 6
 * with 16. Anything else isn't public. */
cx_u32 cx_http_public(cx_u32 family, const cx_u8* bytes) {
    if (family == 4) return (cx_u32)public_v4(bytes);
    if (family == 6) return (cx_u32)public_v6(bytes);
    return 0;
}

/* What went wrong, as std.http's Error numbers it. */
enum { E_OK, E_BAD_URL, E_RESOLVE, E_CONNECT, E_TLS, E_TIMEOUT, E_PROTOCOL, E_TOO_LONG, E_UNAVAILABLE, E_OS, E_CONNECT_TIMEOUT, E_FILE };

/* The HTTP a request asks for, as std.http's Version numbers it (CLX-383): HTTP/1.1; HTTP/2 if the
 * server offers it in the TLS handshake's ALPN, else HTTP/1.1; or HTTP/2 and nothing else, with
 * prior knowledge on http://, h2c. */
enum { V_HTTP1, V_HTTP2, V_HTTP2_ONLY };

/* A request's times, each in nanoseconds from its start, as `cx_http_times` gives them. */
enum { T_RESOLVE, T_CONNECT, T_TLS, T_FIRST_BYTE, T_TOTAL, T_COUNT };

typedef struct {
    char* p;
    size_t len, cap;
} bytes;

/* Room for `n` more bytes. */
static int grow(bytes* b, size_t n) {
    if (b->cap - b->len >= n) return 1;
    size_t cap = b->cap ? b->cap : 256;
    while (cap - b->len < n) cap *= 2;
    char* p = realloc(b->p, cap);
    if (!p) return 0;
    b->p = p, b->cap = cap;
    return 1;
}

static int add(bytes* b, const void* p, size_t n) {
    if (!grow(b, n)) return 0;
    memcpy(b->p + b->len, p, n);
    b->len += n;
    return 1;
}

typedef struct request {
    cx_u32 state; /* 0 running, 1 finished */
    int https;
    /* The method, as the caller wrote it (CLX-353). Every method but GET and HEAD sends the body
     * with its Content-Length, 0 when it's empty, as URLSession sends it, which can't be told not
     * to, and as Python's requests does. A HEAD's response has no body, whatever its
     * Content-Length says. `custom` is a method libcurl only knows by name: not GET, HEAD or POST. */
    char* method;
    int with_body, is_head, custom;
    /* A request over a local socket, local://NAME/... (CLX-480), whose name is in `host`, and the
     * pipe's handle or the socket while it runs, under `mu` for a stream, for closing it. */
    int local;
    intptr_t lh;
    char *url, *host, *target, *head;
    cx_u8* body;
    size_t body_len, limit;
    unsigned port;
    cx_u32 timeout_ms;
    /* The connect limit, for TCP and TLS, within the whole time, and the read limit, the longest
     * wait for any read once it's connected, the status line's too (CLX-502); 0 for none. A
     * connect limit that runs out is E_CONNECT_TIMEOUT. `connected` says the connection is made,
     * and `last_io` when something last came, in now_ms's milliseconds. */
    cx_u32 connect_ms, read_ms;
    int connected;
    cx_u64 last_io;
    /* A download to a file (CLX-356): the file's path, or NULL. `offset` is how long the file was
     * when it's resumed, asked for from there with Range. `file_state` is 0 until the response's
     * status is known, then 1 if its body goes to the file, from `file_base`, `written` bytes so
     * far, or 2 if it doesn't, being neither 200 nor 206. */
    char* to_path;
    cx_u64 offset, file_base, written;
    int file_state;
#ifdef _WIN32
    HANDLE file;
#else
    int file;
#endif
    /* A body that's a file's, read as it's sent (CLX-546): the file's path, or NULL, and the file,
     * open for reading in `src`. `body_len` is how long it was when the request started, and
     * `upload_at` where libcurl reads it next. */
    char* from_path;
    cx_u64 upload_at;
#ifdef _WIN32
    HANDLE src;
#else
    int src;
#endif
    int error;
    cx_i32 code;
    cx_u32 status;
    bytes raw;  /* the response's header lines as they came */
    bytes lines; /* and as std.http reads them */
    bytes reason; /* the status line's reason phrase, in UTF-8; empty in HTTP/2 */
    bytes data;
    /* For a progress bar, read by the program's thread while the request's writes them: how much
     * of the body has come, and its Content-Length plus 1, or 0 until that's known or if there's
     * none. */
    cx_u64 received, expected;
    int sized;
    int version;  /* asked for, V_ */
    /* Every connection it makes must be to a public address (CLX-694), and `refused` says one
     * wasn't, which makes the request's failure E_CONNECT whatever libcurl called it. */
    int public_only, refused;
    /* The certificates it trusts in place of the system's (CLX-707), each in DER after its length
     * in 3 bytes, or NULL for the system's. Every connection it makes, redirects' too, is held to
     * them, and none is shared with a request that trusts others. */
    cx_u8* trust;
    size_t trust_len;
    /* How many redirects it follows, a redirect past them failing it, or with 0, none: the
     * response is the redirect, with its Location and Set-Cookie (CLX-512). A request over a local
     * socket follows none whatever this says. */
    cx_u32 follow;
    cx_u32 used;  /* the HTTP the response came in: 10, 11 or 20, for 1.0, 1.1 and 2 */
    int reused;   /* whether it went over a connection a request before it had opened */
    cx_u64 times[T_COUNT];
#ifdef _WIN32
    HANDLE thread;
    /* With `trust`, the certificates in a store and a chain engine whose only roots they are, and
     * whether trust_check found a server's certificate isn't one of theirs and closed the request
     * before anything was sent. */
    HCERTSTORE roots;
    HCERTCHAINENGINE engine;
    HINTERNET own; /* its own WinHTTP session, which no request without the same trust shares */
    int untrusted;
    /* That session is asynchronous: `wake` is set as a call on the request finishes, with what it
     * gave, and `gone` once WinHTTP is done with the request's handle (see win_wait). */
    HANDLE wake, gone;
    BOOL async_ok;
    DWORD async_err, async_n;
    /* For a stream with `trust`, set by cx_http_stream_close: the request's thread is the only one
     * that uses or closes its handle, and closes it once this is set (see win_wait). */
    HANDLE stop;
    /* Whether its handle is closed, by trust_check or on `stop`, so it's closed once, and the lock
     * it's closed under (see win_shut). */
    int shut;
    SRWLOCK shut_mu;
#else
    pthread_t thread;
    void* easy;              /* on the transfer thread, libcurl's handle */
    struct curl_slist* list; /* and the header lines it sends */
    struct request* queued;  /* the next request waiting for the transfer thread */
    int redirects;           /* on iOS, how many it has followed */
#endif
    int started; /* 1 on a thread of its own, 2 on the transfer thread */
    /* The poller cx_http_wake_on asked to be woken as it finishes, 0 for none, and the hooks to
     * wake it with, set and read atomically. */
    cx_usize wake_hooks;
    cx_u64 wake_net;
    /* A stream, whose body the program reads as it comes (CLX-459). Its status, header lines and
     * version are set before `head_ready`, and not changed after. `data` is what has come that
     * the program hasn't taken, under `mu`, and `taken` what it took last, on its thread. */
    int stream;
    cx_u32 head_ready;
    cx_u32 cancel; /* the program closed it */
    bytes taken;
#ifdef _WIN32
    SRWLOCK mu;
    CONDITION_VARIABLE cv;
    HINTERNET live; /* the WinHTTP request while it runs, under `mu`, for closing it */
#else
    pthread_mutex_t mu;
    pthread_cond_t cv;
    int paused;                /* libcurl's transfer is paused, `data` being full, under `mu` */
    struct request* poked;     /* the next request its transfer thread is to look at again */
    cx_u32 poke;               /* in that queue, or being looked at */
    struct request* waiting;   /* the next stream whose headers haven't come */
    cx_u64 head_deadline;      /* when its headers are due, in now_ms's milliseconds */
    struct request* reads;     /* the next request with a read limit, on its transfer thread */
    long long sent_seen;       /* how much of its body libcurl had sent when last looked at */
    struct pool* pool;
#ifdef CX_IOS
    void* task; /* its NSURLSessionDataTask, retained */
    /* With `trust`, its certificates as a CFArray of SecCertificates, and the NSURLSession of its
     * own it goes on, so its connections are never another request's; both retained. */
    void* anchors;
    void* session;
#endif
#endif
} request;

/* Wakes the poller a program asked to be woken as the request finished, if it asked, from the
 * thread that finished it, after `state` says so (CLX-440). The program's thread can't free the
 * request meanwhile: it waits for this thread first, or for `done_lock`, which this holds there.
 * A stream wakes it too as its headers come and each time some of its body does. */
static void request_tell(request* r) {
    cx_u64 net = __atomic_load_n(&r->wake_net, __ATOMIC_SEQ_CST);
    if (net) ((const cx_net_hooks_t*)__atomic_load_n(&r->wake_hooks, __ATOMIC_ACQUIRE))->wake(net);
}

/* --- streams' locks ------------------------------------------------------------------------- */

/* What a stream keeps of its body before it stops reading from the server until the program
 * takes some, so a program that reads slowly holds this much and the server waits, as TCP's
 * window makes it. */
#define STREAM_KEEP ((size_t)1 << 20)

static cx_u64 now_ms(void) {
#ifdef _WIN32
    return GetTickCount64();
#else
    struct timespec t;
    clock_gettime(CLOCK_MONOTONIC, &t);
    return (cx_u64)t.tv_sec * 1000 + (cx_u64)t.tv_nsec / 1000000;
#endif
}

#define FOREVER ((cx_u64)-1)

#ifdef _WIN32
static void stream_init(request* r) {
    InitializeSRWLock(&r->mu);
    InitializeConditionVariable(&r->cv);
}
static void stream_lock(request* r) { AcquireSRWLockExclusive(&r->mu); }
static void stream_unlock(request* r) { ReleaseSRWLockExclusive(&r->mu); }
static void stream_signal(request* r) { WakeAllConditionVariable(&r->cv); }
/* Waits, holding `mu`, for a signal or `deadline`, in now_ms's milliseconds: 0 once it's past. */
static int stream_sleep(request* r, cx_u64 deadline) {
    DWORD ms = INFINITE;
    if (deadline != FOREVER) {
        cx_u64 now = now_ms();
        if (now >= deadline) return 0;
        ms = deadline - now > 0x7FFFFFFF ? 0x7FFFFFFF : (DWORD)(deadline - now);
    }
    SleepConditionVariableSRW(&r->cv, &r->mu, ms, 0);
    return 1;
}
#else
static void stream_init(request* r) {
    pthread_mutex_init(&r->mu, NULL);
    pthread_condattr_t a;
    pthread_condattr_init(&a);
#ifndef __APPLE__
    pthread_condattr_setclock(&a, CLOCK_MONOTONIC);
#endif
    pthread_cond_init(&r->cv, &a);
    pthread_condattr_destroy(&a);
}
static void stream_lock(request* r) { pthread_mutex_lock(&r->mu); }
static void stream_unlock(request* r) { pthread_mutex_unlock(&r->mu); }
static void stream_signal(request* r) { pthread_cond_broadcast(&r->cv); }
static int stream_sleep(request* r, cx_u64 deadline) {
    if (deadline == FOREVER) {
        pthread_cond_wait(&r->cv, &r->mu);
        return 1;
    }
    cx_u64 now = now_ms();
    if (now >= deadline) return 0;
    cx_u64 ms = deadline - now;
#ifdef __APPLE__
    struct timespec rel = {(time_t)(ms / 1000), (long)(ms % 1000) * 1000000};
    pthread_cond_timedwait_relative_np(&r->cv, &r->mu, &rel);
#else
    struct timespec at;
    clock_gettime(CLOCK_MONOTONIC, &at);
    at.tv_sec += (time_t)(ms / 1000);
    at.tv_nsec += (long)(ms % 1000) * 1000000;
    if (at.tv_nsec >= 1000000000) at.tv_sec++, at.tv_nsec -= 1000000000;
    pthread_cond_timedwait(&r->cv, &r->mu, &at);
#endif
    return 1;
}
#endif

/* Says, from the request's thread, that something the program may be waiting for has happened:
 * the headers came, some of the body did, or it finished, which `state` says first. */
static void stream_tell(request* r) {
    stream_lock(r);
    stream_signal(r);
    stream_unlock(r);
    request_tell(r);
}

/* Says the stream's status, header lines and version are set. */
static void stream_head(request* r) {
    __atomic_store_n(&r->head_ready, 1, __ATOMIC_RELEASE);
    stream_tell(r);
}

/* Keeps `n` bytes of the body for the program to take. */
static void stream_add(request* r, const void* p, size_t n) {
    stream_lock(r);
    if (!add(&r->data, p, n)) cx_panic_capacity_held();
    __atomic_store_n(&r->received, __atomic_load_n(&r->received, __ATOMIC_RELAXED) + n, __ATOMIC_RELAXED);
    stream_signal(r);
    stream_unlock(r);
    request_tell(r);
}

/* A download's file (CLX-356), below the requests over local sockets: whether its body goes to the
 * file, which is opened once its status is known; some of its body; and its end, which closes it. */
static int file_open(request* r, cx_u32 status);
static int body_take(request* r, const void* p, size_t n);
static void file_end(request* r);
#ifndef CX_IOS
/* And a body sent from a file (CLX-546): `n` bytes of it from `at`. */
static int source_read(request* r, cx_u64 at, void* p, size_t n);
#endif

static void request_free(request* r) {
    file_end(r);
    free(r->method), free(r->url), free(r->host), free(r->target), free(r->head), free(r->body), free(r->to_path);
    free(r->from_path), free(r->trust);
    free(r->raw.p), free(r->lines.p), free(r->reason.p), free(r->data.p), free(r->taken.p);
#ifdef _WIN32
    if (r->stop) CloseHandle(r->stop);
#else
    if (r->stream) {
        pthread_mutex_destroy(&r->mu);
        pthread_cond_destroy(&r->cv);
    }
#endif
#ifdef CX_IOS
    if (r->task) [(id)r->task release];
    if (r->anchors) CFRelease(r->anchors);
    if (r->session) {
        /* Finished already, or ended by a stream's closing, so it's let go. */
        [(NSURLSession*)r->session invalidateAndCancel];
        [(id)r->session release];
    }
#endif
    free(r);
}

/* --- the tables of requests and WebSockets ------------------------------------------------- */

/* Each kind has a table of its own, so a handle to one is never taken for the other. */
typedef struct {
    void* p;
    cx_u32 gen;
} slot;

typedef struct {
    slot* slots;
    cx_u32 count;
} table;

static table requests, sockets;
#ifdef _WIN32
static SRWLOCK table_lock = SRWLOCK_INIT;
static void lock(void) { AcquireSRWLockExclusive(&table_lock); }
static void unlock(void) { ReleaseSRWLockExclusive(&table_lock); }
#else
static pthread_mutex_t table_lock = PTHREAD_MUTEX_INITIALIZER;
static void lock(void) { pthread_mutex_lock(&table_lock); }
static void unlock(void) { pthread_mutex_unlock(&table_lock); }
#endif

static cx_u64 table_add(table* t, void* p) {
    lock();
    cx_u32 i = 0;
    while (i < t->count && t->slots[i].p) i++;
    if (i == t->count) {
        cx_u32 n = t->count ? t->count * 2 : 16;
        slot* s = realloc(t->slots, n * sizeof(slot));
        if (!s) cx_panic_capacity();
        memset(s + t->count, 0, (n - t->count) * sizeof(slot));
        t->slots = s, t->count = n;
    }
    t->slots[i].p = p;
    cx_u64 h = (cx_u64)t->slots[i].gen << 32 | (i + 1);
    unlock();
    return h;
}

static void* table_find(table* t, cx_u64 h) {
    cx_u32 i = (cx_u32)h - 1, gen = (cx_u32)(h >> 32);
    lock();
    void* p = i < t->count && t->slots[i].gen == gen ? t->slots[i].p : NULL;
    unlock();
    return p;
}

static void table_remove(table* t, cx_u64 h) {
    cx_u32 i = (cx_u32)h - 1, gen = (cx_u32)(h >> 32);
    lock();
    if (i < t->count && t->slots[i].gen == gen && t->slots[i].p) {
        t->slots[i].p = NULL;
        t->slots[i].gen++;
    }
    unlock();
}

static request* request_of(cx_u64 h) { return table_find(&requests, h); }

/* --- URLs ---------------------------------------------------------------------------------- */

static int lower(int c) { return c >= 'A' && c <= 'Z' ? c + 32 : c; }

static int starts_ci(const char* s, size_t n, const char* t) {
    size_t k = strlen(t);
    if (n < k) return 0;
    for (size_t i = 0; i < k; i++) {
        if (lower((unsigned char)s[i]) != t[i]) return 0;
    }
    return 1;
}

static char* dup_text(const char* s, size_t n) {
    char* p = malloc(n + 1);
    if (!p) cx_panic_capacity();
    memcpy(p, s, n);
    p[n] = 0;
    return p;
}

static int hex(int c) { return c >= '0' && c <= '9' ? c - '0' : c >= 'a' && c <= 'f' ? c - 'a' + 10 : c >= 'A' && c <= 'F' ? c - 'A' + 10 : -1; }

/* "local://", a local socket's name, percent-encoded, and the path, as std.net names them: 1 to
 * 100 letters, digits, '.', '-' and '_', or a Unix socket's path, "local://%2Frun%2Fx.sock/", which
 * on Windows may have '\' or ':' in it instead (CLX-382). */
static int parse_local(request* r, const char* u, size_t n) {
    size_t end = 0;
    while (end < n && u[end] != '#') end++;
    size_t i = 8, s = i;
    while (i < end && u[i] != '/' && u[i] != '?') i++;
    char name[256];
    size_t k = 0;
    int path = 0;
    for (size_t j = s; j < i; j++) {
        int c = (unsigned char)u[j];
        if (c == '%' && j + 2 < i + 1 && hex(u[j + 1]) >= 0 && hex(u[j + 2]) >= 0) {
            c = hex(u[j + 1]) * 16 + hex(u[j + 2]);
            j += 2;
        }
        if (c == 0 || k + 1 >= sizeof name) return 0;
        if (c == '/') path = 1;
#ifdef _WIN32
        if (c == '\\' || c == ':') path = 1;
#endif
        name[k++] = (char)c;
    }
    name[k] = 0;
    if (k == 0) return 0;
    for (size_t j = 0; j < k && !path; j++) {
        int c = (unsigned char)name[j];
        if (!((c >= 'a' && c <= 'z') || (c >= 'A' && c <= 'Z') || (c >= '0' && c <= '9') || c == '.' || c == '-' || c == '_')) return 0;
    }
    if (!path && k > 100) return 0;
    r->local = 1;
    r->https = 0;
    r->port = 0;
    r->host = dup_text(name, k);
    if (i == end || u[i] == '?') {
        r->target = malloc(end - i + 2);
        if (!r->target) cx_panic_capacity();
        r->target[0] = '/';
        memcpy(r->target + 1, u + i, end - i);
        r->target[end - i + 1] = 0;
    } else {
        r->target = dup_text(u + i, end - i);
    }
    r->url = dup_text(u, end);
    return 1;
}

/* "http://" or "https://", a host, a port if it isn't the scheme's, and the rest. Only printable
 * ASCII, so the caller encodes anything else; no user and password before the host; and the
 * fragment, after '#', isn't sent, as browsers and Java don't send it. */
static int parse_url(request* r, const char* u, size_t n) {
    for (size_t k = 0; k < n; k++) {
        if ((unsigned char)u[k] <= 0x20 || (unsigned char)u[k] >= 0x7f) return 0;
    }
    size_t i;
    if (starts_ci(u, n, "local://")) return parse_local(r, u, n);
    if (starts_ci(u, n, "https://")) r->https = 1, i = 8;
    else if (starts_ci(u, n, "http://")) r->https = 0, i = 7;
    else return 0;
    size_t end = 0;
    while (end < n && u[end] != '#') end++;
    size_t hs = i, he;
    if (i < end && u[i] == '[') {
        while (i < end && u[i] != ']') i++;
        if (i == end) return 0;
        hs++, he = i++;
    } else {
        while (i < end && u[i] != ':' && u[i] != '/' && u[i] != '?') i++;
        he = i;
    }
    if (he == hs) return 0;
    for (size_t k = hs; k < he; k++) {
        if (u[k] == '@') return 0;
    }
    r->port = r->https ? 443 : 80;
    if (i < end && u[i] == ':') {
        i++;
        size_t ds = i;
        unsigned port = 0;
        while (i < end && u[i] >= '0' && u[i] <= '9' && i - ds < 5) port = port * 10 + (unsigned)(u[i++] - '0');
        if (i > ds) {
            if (port == 0 || port > 65535) return 0;
            r->port = port;
        }
    }
    if (i < end && u[i] != '/' && u[i] != '?') return 0;
    r->host = dup_text(u + hs, he - hs);
    if (i == end || u[i] == '?') {
        r->target = malloc(end - i + 2);
        if (!r->target) cx_panic_capacity();
        r->target[0] = '/';
        memcpy(r->target + 1, u + i, end - i);
        r->target[end - i + 1] = 0;
    } else {
        r->target = dup_text(u + i, end - i);
    }
    r->url = dup_text(u, end);
    return 1;
}

/* Whether the caller's header lines name `name`. */
static int has_header(const char* head, const char* name) {
    size_t k = strlen(name);
    for (const char* line = head; *line;) {
        if (starts_ci(line, strlen(line), name) && line[k] == ':') return 1;
        const char* next = strstr(line, "\r\n");
        if (!next) break;
        line = next + 2;
    }
    return 0;
}

/* The Content-Length the response's header lines in `raw` give, plus 1, or 0 if they give none. */
static cx_u64 content_length(const bytes* raw) {
    const char* p = raw->p;
    size_t n = raw->len, i = 0;
    while (i < n) {
        size_t s = i;
        while (i < n && p[i] != '\n') i++;
        if (starts_ci(p + s, i - s, "content-length:")) {
            size_t k = s + 15;
            while (k < i && (p[k] == ' ' || p[k] == '\t')) k++;
            cx_u64 v = 0;
            int digits = 0;
            while (k < i && p[k] >= '0' && p[k] <= '9' && digits < 19) v = v * 10 + (cx_u64)(p[k++] - '0'), digits++;
            return digits ? v + 1 : 0;
        }
        i++;
    }
    return 0;
}

/* Says how much of the body has come, for a progress bar: with the Content-Length the first
 * time, which for a HEAD is the length a GET would give, not this body's. A download that's
 * resumed counts what its file had too (CLX-356). */
static void note_progress(request* r) {
    if (!r->sized) {
        r->sized = 1;
        cx_u64 length = content_length(&r->raw);
        if (length && r->file_state == 1) length += r->file_base;
        if (!r->is_head) __atomic_store_n(&r->expected, length, __ATOMIC_RELAXED);
    }
    cx_u64 got = r->file_state == 1 ? r->file_base + r->written : (cx_u64)r->data.len;
    __atomic_store_n(&r->received, got, __ATOMIC_RELAXED);
}

/* The value of the header `name` in the head `raw`, or NULL, and its length in `*len`. */
static const char* head_value(const bytes* raw, const char* name, size_t* len) {
    size_t k = strlen(name), i = 0;
    while (i < raw->len) {
        size_t s = i;
        while (i < raw->len && raw->p[i] != '\n') i++;
        if (i - s > k && starts_ci(raw->p + s, i - s, name) && raw->p[s + k] == ':') {
            size_t v = s + k + 1, e = i;
            while (v < e && (raw->p[v] == ' ' || raw->p[v] == '\t')) v++;
            while (e > v && (raw->p[e - 1] == '\r' || raw->p[e - 1] == ' ' || raw->p[e - 1] == '\t')) e--;
            *len = e - v;
            return raw->p + v;
        }
        i++;
    }
    return NULL;
}

/* The header lines from `raw` as "name:value\r\n" in UTF-8: the status line dropped, each value
 * trimmed, and lines with no name dropped. With `latin1` the bytes are Latin-1, and otherwise
 * UTF-8 already. */
static int tidy_headers(request* r, int latin1) {
    const char* p = r->raw.p;
    size_t n = r->raw.len, i = 0;
    while (i < n) {
        size_t s = i;
        while (i < n && p[i] != '\n') i++;
        size_t e = i++;
        if (e > s && p[e - 1] == '\r') e--;
        if (e - s >= 5 && memcmp(p + s, "HTTP/", 5) == 0) continue;
        size_t c = s;
        while (c < e && p[c] != ':') c++;
        if (c == s || c == e) continue;
        size_t vs = c + 1, ve = e;
        while (vs < ve && (p[vs] == ' ' || p[vs] == '\t')) vs++;
        while (ve > vs && (p[ve - 1] == ' ' || p[ve - 1] == '\t')) ve--;
        for (size_t k = s; k < ve; k++) {
            if (k == c + 1) k = vs;
            if (k == ve) break;
            unsigned char b = (unsigned char)p[k];
            if (latin1 && b >= 0x80) {
                char two[2] = {(char)(0xC0 | b >> 6), (char)(0x80 | (b & 0x3F))};
                if (!add(&r->lines, two, 2)) return 0;
            } else if (!add(&r->lines, &p[k], 1)) {
                return 0;
            }
        }
        if (!add(&r->lines, "\r\n", 2)) return 0;
    }
    return 1;
}

/* The HTTP of a status line, "HTTP/1.1 200 OK" or "HTTP/2 200": 10, 11 or 20, or 0. */
static cx_u32 line_version(const char* p, size_t n) {
    if (n < 6 || memcmp(p, "HTTP/", 5) != 0 || p[5] < '0' || p[5] > '9') return 0;
    cx_u32 v = (cx_u32)(p[5] - '0') * 10;
    if (n >= 8 && p[6] == '.' && p[7] >= '0' && p[7] <= '9') v += (cx_u32)(p[7] - '0');
    return v;
}

/* The reason phrase of the status line `raw` starts with, "HTTP/1.1 404 Not Found", into `reason`
 * in UTF-8, its bytes read as Latin-1 if `latin1` (CLX-502). HTTP/2's status line has none. */
static void set_reason(request* r, int latin1) {
    r->reason.len = 0;
    const char* p = r->raw.p;
    size_t e = 0;
    while (e < r->raw.len && p[e] != '\n') e++;
    if (e > 0 && p[e - 1] == '\r') e--;
    cx_u32 v = line_version(p, e);
    if (v == 0 || v >= 20) return;
    size_t i = 0;
    while (i < e && p[i] != ' ') i++;
    while (i < e && p[i] == ' ') i++;
    while (i < e && p[i] >= '0' && p[i] <= '9') i++;
    if (i < e && p[i] == ' ') i++;
    for (; i < e; i++) {
        unsigned char b = (unsigned char)p[i];
        char two[2] = {(char)(0xC0 | b >> 6), (char)(0x80 | (b & 0x3F))};
        if (!(latin1 && b >= 0x80 ? add(&r->reason, two, 2) : add(&r->reason, &p[i], 1))) cx_panic_capacity();
    }
}

/* The timeout that ran out: the connect limit, if the request has one, no longer than the whole
 * time, and the connection isn't made, or else the whole time or the read limit. */
static int timed_out(request* r) {
    return !r->connected && r->connect_ms && r->connect_ms <= r->timeout_ms ? E_CONNECT_TIMEOUT : E_TIMEOUT;
}

/* When the next read must have given something by, in now_ms's milliseconds: `deadline`, or
 * sooner with a read limit. */
static cx_u64 read_by(request* r, cx_u64 deadline) {
    if (!r->read_ms) return deadline;
    cx_u64 by = now_ms() + r->read_ms;
    return by < deadline ? by : deadline;
}

/* --- Windows: WinHTTP ---------------------------------------------------------------------- */

#ifdef _WIN32

/* HTTP/2 and the request's times, from Windows 10 1607's and later's WinHTTP, numbered here for
 * SDKs older than them. */
#ifndef WINHTTP_OPTION_ENABLE_HTTP_PROTOCOL
#define WINHTTP_OPTION_ENABLE_HTTP_PROTOCOL 133
#define WINHTTP_OPTION_HTTP_PROTOCOL_USED 134
#define WINHTTP_PROTOCOL_FLAG_HTTP2 0x1
#endif
#ifndef WINHTTP_OPTION_REQUEST_TIMES
#define WINHTTP_OPTION_REQUEST_TIMES 142
#endif
#ifndef WINHTTP_OPTION_HTTP_PROTOCOL_REQUIRED
#define WINHTTP_OPTION_HTTP_PROTOCOL_REQUIRED 145
#endif
#ifndef WINHTTP_IGNORE_REQUEST_TOTAL_LENGTH
#define WINHTTP_IGNORE_REQUEST_TOTAL_LENGTH 0
#endif
#ifndef ERROR_WINHTTP_HTTP_PROTOCOL_MISMATCH
#define ERROR_WINHTTP_HTTP_PROTOCOL_MISMATCH (WINHTTP_ERROR_BASE + 190)
#endif

/* WINHTTP_REQUEST_TIMES: performance-counter ticks, at the points WINHTTP_REQUEST_TIME_ENTRY
 * numbers, of which these are used. A step the request didn't take, as on a connection that was
 * open already, keeps the time of the request that took it. */
typedef struct {
    ULONG count;
    ULONGLONG at[64];
} request_times;
enum { W_ACQUIRE = 2, W_RESOLVED = 6, W_CONNECTED = 8, W_TLS_1 = 10, W_TLS_2 = 12, W_TLS_3 = 14, W_HEADERS = 25, W_ENTRIES = 36 };

static HINTERNET session;
static cx_u32 session_state;

static void session_open(void) {
    session = WinHttpOpen(L"Calx", WINHTTP_ACCESS_TYPE_NO_PROXY, WINHTTP_NO_PROXY_NAME, WINHTTP_NO_PROXY_BYPASS, 0);
}

/* Hosts that HTTP/2 requests go to over TLS. WinHTTP shares kept connections between all of a
 * program's sessions, and a request that offers HTTP/2 goes over a kept HTTP/1.1 connection to
 * the host if there is one, unless it requires HTTP/2. So it requires it, unless the host is
 * known not to take it: a server that doesn't fails it with ERROR_WINHTTP_HTTP_PROTOCOL_MISMATCH,
 * and it's made again in HTTP/1.1. And WinHTTP shares a connection between requests only once
 * it's open, so while one request is opening an HTTP/2 connection to a host, the others wait to go
 * over it, as libcurl's CURLOPT_PIPEWAIT has them wait, rather than each open their own. A host is
 * free, with no request opening one; opening; or open, once a request to it has been answered,
 * when the requests after go at once. */
enum { HOST_FREE, HOST_OPENING, HOST_OPEN };
typedef struct host_state {
    struct host_state* next;
    int state;
    int h1; /* known not to take HTTP/2 */
    unsigned port;
    char name[];
} host_state;
static host_state* hosts;
static SRWLOCK hosts_lock = SRWLOCK_INIT;
static CONDITION_VARIABLE hosts_cond = CONDITION_VARIABLE_INIT;
static DWORD left(ULONGLONG deadline);

/* The request's host, kept for as long as the program runs. Waits, until the deadline, while
 * another request is opening a connection to it, and says whether this one is to open it. */
static host_state* host_wait(request* r, ULONGLONG deadline, int* opening) {
    AcquireSRWLockExclusive(&hosts_lock);
    host_state* h = hosts;
    while (h && (h->port != r->port || strcmp(h->name, r->host) != 0)) h = h->next;
    if (!h) {
        size_t n = strlen(r->host);
        h = calloc(1, sizeof(host_state) + n + 1);
        if (!h) cx_panic_capacity_held();
        memcpy(h->name, r->host, n + 1);
        h->port = r->port;
        h->next = hosts;
        hosts = h;
    }
    while (!h->h1 && h->state == HOST_OPENING && GetTickCount64() < deadline) {
        SleepConditionVariableSRW(&hosts_cond, &hosts_lock, left(deadline), 0);
    }
    *opening = !h->h1 && h->state == HOST_FREE;
    if (*opening) h->state = HOST_OPENING;
    ReleaseSRWLockExclusive(&hosts_lock);
    return h;
}

static int host_h1(host_state* h) {
    AcquireSRWLockShared(&hosts_lock);
    int h1 = h->h1;
    ReleaseSRWLockShared(&hosts_lock);
    return h1;
}

/* Says the connection the request that's opening one to the host opened has answered, or that it
 * failed, so another may open one. */
static void host_release(host_state* h, int answered) {
    AcquireSRWLockExclusive(&hosts_lock);
    h->state = answered ? HOST_OPEN : HOST_FREE;
    WakeAllConditionVariable(&hosts_cond);
    ReleaseSRWLockExclusive(&hosts_lock);
}

/* Says the server doesn't take HTTP/2, so requests to it go at once, in HTTP/1.1. */
static void host_mark_h1(host_state* h) {
    AcquireSRWLockExclusive(&hosts_lock);
    h->h1 = 1;
    WakeAllConditionVariable(&hosts_cond);
    ReleaseSRWLockExclusive(&hosts_lock);
}

static wchar_t* widen(const char* s) {
    int n = MultiByteToWideChar(CP_UTF8, 0, s, -1, NULL, 0);
    wchar_t* w = malloc((size_t)(n > 0 ? n : 1) * sizeof(wchar_t));
    if (!w) cx_panic_capacity();
    if (n <= 0 || !MultiByteToWideChar(CP_UTF8, 0, s, -1, w, n)) w[0] = 0;
    return w;
}

static int win_error(DWORD e) {
    switch (e) {
    case ERROR_WINHTTP_INVALID_URL:
    case ERROR_WINHTTP_UNRECOGNIZED_SCHEME: return E_BAD_URL;
    case ERROR_WINHTTP_NAME_NOT_RESOLVED: return E_RESOLVE;
    case ERROR_WINHTTP_CANNOT_CONNECT: return E_CONNECT;
    case ERROR_WINHTTP_TIMEOUT: return E_TIMEOUT;
    case ERROR_WINHTTP_SECURE_FAILURE:
    case ERROR_WINHTTP_SECURE_CERT_DATE_INVALID:
    case ERROR_WINHTTP_SECURE_CERT_CN_INVALID:
    case ERROR_WINHTTP_SECURE_INVALID_CA:
    case ERROR_WINHTTP_SECURE_CERT_REV_FAILED:
    case ERROR_WINHTTP_SECURE_CHANNEL_ERROR:
    case ERROR_WINHTTP_SECURE_INVALID_CERT:
    case ERROR_WINHTTP_SECURE_CERT_REVOKED:
    case ERROR_WINHTTP_SECURE_CERT_WRONG_USAGE:
    case ERROR_WINHTTP_CLIENT_AUTH_CERT_NEEDED: return E_TLS;
    case ERROR_WINHTTP_CONNECTION_ERROR:
    case ERROR_WINHTTP_INVALID_SERVER_RESPONSE:
    case ERROR_WINHTTP_REDIRECT_FAILED:
    case ERROR_WINHTTP_HEADER_SIZE_OVERFLOW:
    case ERROR_WINHTTP_HTTP_PROTOCOL_MISMATCH:
    case ERROR_WINHTTP_RESPONSE_DRAIN_OVERFLOW: return E_PROTOCOL;
    default: return E_OS;
    }
}

/* What's left of the time, at least 1 ms, since WinHTTP takes 0 as no limit. */
static DWORD left(ULONGLONG deadline) {
    ULONGLONG now = GetTickCount64();
    return now + 1 >= deadline ? 1 : (DWORD)(deadline - now);
}

/* What a read may wait: what's left of the time, or less with a read limit (CLX-502). */
static DWORD read_left(request* r, ULONGLONG deadline) {
    DWORD ms = left(deadline);
    return r->read_ms && r->read_ms < ms ? r->read_ms : ms;
}

/* `d` performance-counter ticks, at `f` a second, in nanoseconds. */
static cx_u64 tick_ns(LONGLONG d, LONGLONG f) {
    if (d <= 0) return 0;
    return (cx_u64)(d / f) * 1000000000u + (cx_u64)(d % f) * 1000000000u / (cx_u64)f;
}

/* The request's times from WinHTTP, from `t0`, when it started, and whether its connection was
 * open already: then it was made before the request asked for one. A WinHTTP without them gives
 * the total alone. */
static void win_times(request* r, HINTERNET q, LONGLONG t0) {
    LARGE_INTEGER now, f;
    QueryPerformanceCounter(&now);
    QueryPerformanceFrequency(&f);
    r->times[T_TOTAL] = tick_ns(now.QuadPart - t0, f.QuadPart);
    request_times t;
    memset(&t, 0, sizeof t);
    t.count = W_ENTRIES;
    DWORD n = sizeof t;
    if (!WinHttpQueryOption(q, WINHTTP_OPTION_REQUEST_TIMES, &t, &n) || t.count <= W_HEADERS) return;
    LONGLONG at[W_ENTRIES];
    for (int i = 0; i < W_ENTRIES; i++) at[i] = (LONGLONG)t.at[i] - t0;
    r->reused = at[W_CONNECTED] <= (at[W_ACQUIRE] > 0 ? at[W_ACQUIRE] : 0);
    r->times[T_RESOLVE] = tick_ns(at[W_RESOLVED], f.QuadPart);
    r->times[T_FIRST_BYTE] = tick_ns(at[W_HEADERS], f.QuadPart);
    if (r->reused) return;
    r->times[T_CONNECT] = tick_ns(at[W_CONNECTED], f.QuadPart);
    if (r->https) {
        LONGLONG tls = at[W_TLS_1];
        if (at[W_TLS_2] > tls) tls = at[W_TLS_2];
        if (at[W_TLS_3] > tls) tls = at[W_TLS_3];
        r->times[T_TLS] = tick_ns(tls, f.QuadPart);
    }
}

static BOOL w_write(request* r, HINTERNET q, LPCVOID p, DWORD n, DWORD* put);

/* Writes a body from a file after the request's head (CLX-546), in parts, each within what's left of
 * the whole time: 0, -1 if WinHTTP failed, with its error in GetLastError, or what else went wrong. */
static int win_write_file(request* r, HINTERNET q, ULONGLONG deadline) {
    char* chunk = malloc(65536);
    if (!chunk) cx_panic_capacity();
    int e = 0;
    for (cx_u64 at = 0; at < r->body_len && !e;) {
        if (GetTickCount64() >= deadline) {
            e = E_TIMEOUT;
            break;
        }
        DWORD ms = left(deadline);
        WinHttpSetOption(q, WINHTTP_OPTION_SEND_TIMEOUT, &ms, sizeof ms);
        size_t n = r->body_len - at < 65536 ? (size_t)(r->body_len - at) : 65536;
        if ((e = source_read(r, at, chunk, n)) != 0) break;
        DWORD put = 0;
        if (!w_write(r, q, chunk, (DWORD)n, &put)) e = -1;
        else if (put == 0) e = E_PROTOCOL;
        at += put;
    }
    free(chunk);
    return e;
}

/* Whether the request, as WinHTTP will send it again, has a body: not once a redirect has made it a
 * GET. */
static int win_keeps_body(HINTERNET q) {
    wchar_t verb[32] = {0};
    DWORD size = sizeof verb - sizeof(wchar_t);
    if (!WinHttpQueryHeaders(q, WINHTTP_QUERY_REQUEST_METHOD, WINHTTP_HEADER_NAME_BY_INDEX, verb, &size, WINHTTP_NO_HEADER_INDEX)) return 1;
    return wcscmp(verb, L"GET") != 0 && wcscmp(verb, L"HEAD") != 0;
}

/* --- Windows: a request's own trusted certificates (CLX-707) ------------------------------- *
 *
 * A request with `trust` has SECURITY_FLAG_IGNORE_UNKNOWN_CA, so WinHTTP's own check against the
 * system's roots lets a certificate it doesn't know through, while still checking its name and
 * dates. Before anything is sent over a connection, new or kept, WinHTTP calls trust_check, which
 * builds the server's chain with an engine whose only roots are the request's, and closes the
 * request unless it's trusted. It goes on a WinHTTP session of its own, in WinHTTP's asynchronous
 * mode, the one in which closing a request's handle while a call on it is under way is how it's
 * ended (WinHTTP's documentation rules that out for a synchronous request). Only the request's
 * own thread, or trust_check, closes its handle, so nothing calls WinHTTP with it once it's
 * closed: a stream the program closes says so by `stop` (see win_wait). Its connection isn't
 * kept for another request, and it's made in HTTP/1.1, whose connections WinHTTP never shares
 * while one is in use (see `begin`). */

#ifndef CERT_CHAIN_EXCLUSIVE_ENABLE_CA_FLAG
#define CERT_CHAIN_EXCLUSIVE_ENABLE_CA_FLAG 0x00000001
#endif
#ifndef CERT_CHAIN_DISABLE_AIA
#define CERT_CHAIN_DISABLE_AIA 0x00002000
#endif

/* crypt32's calls, found when the first request with `trust` runs, as the compiler links a
 * program with the libraries every request needs, and no more. */
static struct {
    HCERTSTORE(WINAPI* open_store)(LPCSTR, DWORD, ULONG_PTR, DWORD, const void*);
    BOOL(WINAPI* add_encoded)(HCERTSTORE, DWORD, const BYTE*, DWORD, DWORD, PCCERT_CONTEXT*);
    BOOL(WINAPI* close_store)(HCERTSTORE, DWORD);
    BOOL(WINAPI* create_engine)(PCERT_CHAIN_ENGINE_CONFIG, HCERTCHAINENGINE*);
    void(WINAPI* free_engine)(HCERTCHAINENGINE);
    BOOL(WINAPI* get_chain)(HCERTCHAINENGINE, PCCERT_CONTEXT, LPFILETIME, HCERTSTORE, PCERT_CHAIN_PARA, DWORD, LPVOID, PCCERT_CHAIN_CONTEXT*);
    void(WINAPI* free_chain)(PCCERT_CHAIN_CONTEXT);
    BOOL(WINAPI* free_cert)(PCCERT_CONTEXT);
    BOOL(WINAPI* verify_policy)(LPCSTR, PCCERT_CHAIN_CONTEXT, PCERT_CHAIN_POLICY_PARA, PCERT_CHAIN_POLICY_STATUS);
    PCCERT_CONTEXT(WINAPI* next_cert)(HCERTSTORE, PCCERT_CONTEXT);
} c32;
static int c32_loaded;
static cx_u32 c32_state;

static void c32_load(void) {
    HMODULE m = LoadLibraryW(L"crypt32.dll");
    if (!m) return;
    const char* names[10] = {"CertOpenStore", "CertAddEncodedCertificateToStore", "CertCloseStore", "CertCreateCertificateChainEngine",
                             "CertFreeCertificateChainEngine", "CertGetCertificateChain", "CertFreeCertificateChain", "CertFreeCertificateContext",
                             "CertVerifyCertificateChainPolicy", "CertEnumCertificatesInStore"};
    FARPROC fns[10];
    for (int i = 0; i < 10; i++) {
        fns[i] = GetProcAddress(m, names[i]);
        if (!fns[i]) return;
    }
    memcpy(&c32.verify_policy, &fns[8], sizeof(FARPROC));
    memcpy(&c32.next_cert, &fns[9], sizeof(FARPROC));
    memcpy(&c32.open_store, &fns[0], sizeof(FARPROC));
    memcpy(&c32.add_encoded, &fns[1], sizeof(FARPROC));
    memcpy(&c32.close_store, &fns[2], sizeof(FARPROC));
    memcpy(&c32.create_engine, &fns[3], sizeof(FARPROC));
    memcpy(&c32.free_engine, &fns[4], sizeof(FARPROC));
    memcpy(&c32.get_chain, &fns[5], sizeof(FARPROC));
    memcpy(&c32.free_chain, &fns[6], sizeof(FARPROC));
    memcpy(&c32.free_cert, &fns[7], sizeof(FARPROC));
    c32_loaded = 1;
}

/* The certificates in `trust` in a store, and the chain engine whose only roots they are, both the
 * caller's to let go. 0, or E_TLS if Windows can't read one as a certificate, or E_UNAVAILABLE if
 * it can't make the engine. */
static int win_own_roots(const cx_u8* trust, size_t trust_len, HCERTSTORE* roots, HCERTCHAINENGINE* engine) {
    once(&c32_state, c32_load);
    if (!c32_loaded) return E_UNAVAILABLE;
    *roots = c32.open_store(CERT_STORE_PROV_MEMORY, 0, 0, CERT_STORE_CREATE_NEW_FLAG, NULL);
    if (!*roots) return E_UNAVAILABLE;
    for (size_t at = 0; at + 3 <= trust_len;) {
        size_t n = (size_t)trust[at] << 16 | (size_t)trust[at + 1] << 8 | trust[at + 2];
        at += 3;
        if (n > trust_len - at) return E_TLS;
        if (!c32.add_encoded(*roots, X509_ASN_ENCODING, trust + at, (DWORD)n, CERT_STORE_ADD_ALWAYS, NULL)) {
            return E_TLS;
        }
        at += n;
    }
    /* CERT_CHAIN_ENGINE_CONFIG as Windows 8 lays it out, with dwExclusiveFlags, which
     * mingw-w64's headers leave out. */
    struct {
        DWORD cbSize;
        HCERTSTORE hRestrictedRoot, hRestrictedTrust, hRestrictedOther;
        DWORD cAdditionalStore;
        HCERTSTORE* rghAdditionalStore;
        DWORD dwFlags, dwUrlRetrievalTimeout, MaximumCachedCertificates, CycleDetectionModulus;
        HCERTSTORE hExclusiveRoot, hExclusiveTrustedPeople;
        DWORD dwExclusiveFlags;
    } config;
    memset(&config, 0, sizeof config);
    config.cbSize = sizeof config;
    /* Nothing is fetched: the chain is built from what the server sent and the certificates the
     * system has. */
    config.dwFlags = CERT_CHAIN_CACHE_ONLY_URL_RETRIEVAL;
    config.hExclusiveRoot = *roots;
    /* An authority's certificate that isn't self-signed is trusted as a root too, as libcurl's
     * OpenSSL takes one in a CA file. */
    config.dwExclusiveFlags = CERT_CHAIN_EXCLUSIVE_ENABLE_CA_FLAG;
    if (!c32.create_engine((PCERT_CHAIN_ENGINE_CONFIG)&config, engine)) {
        *engine = NULL;
        return E_UNAVAILABLE;
    }
    return 0;
}

/* The chain `engine` builds from `cert`, for a server's use, with nothing fetched, or NULL. */
static PCCERT_CHAIN_CONTEXT win_chain(HCERTCHAINENGINE engine, PCCERT_CONTEXT cert) {
    char server_auth[] = szOID_PKIX_KP_SERVER_AUTH;
    LPSTR usage = server_auth;
    CERT_CHAIN_PARA para;
    memset(&para, 0, sizeof para);
    para.cbSize = sizeof para;
    para.RequestedUsage.dwType = USAGE_MATCH_TYPE_AND;
    para.RequestedUsage.Usage.cUsageIdentifier = 1;
    para.RequestedUsage.Usage.rgpszUsageIdentifier = &usage;
    PCCERT_CHAIN_CONTEXT chain = NULL;
    DWORD flags = CERT_CHAIN_CACHE_ONLY_URL_RETRIEVAL | CERT_CHAIN_DISABLE_AIA;
    return CX_PROBED(SYSTEM, c32.get_chain(engine, cert, NULL, cert->hCertStore, &para, flags, NULL, &chain)) ? chain : NULL;
}

/* The request's own roots, and what its thread and WinHTTP's tell each other by. */
static int win_trust_open(request* r) {
    int e = win_own_roots(r->trust, r->trust_len, &r->roots, &r->engine);
    if (e) return e;
    r->wake = CreateEventW(NULL, FALSE, FALSE, NULL);
    r->gone = CreateEventW(NULL, TRUE, FALSE, NULL);
    if (!r->wake || !r->gone) {
        r->code = (cx_i32)GetLastError();
        return E_OS;
    }
    /* A session of its own, as WinHTTP remembers a server's certificate it took, the unknown root
     * let through, for the session's later requests to that server, which would then take it
     * without the system's roots. */
    r->own = WinHttpOpen(L"Calx", WINHTTP_ACCESS_TYPE_NO_PROXY, WINHTTP_NO_PROXY_NAME, WINHTTP_NO_PROXY_BYPASS, WINHTTP_FLAG_ASYNC);
    if (!r->own) {
        r->code = (cx_i32)GetLastError();
        return E_OS;
    }
    return 0;
}

static void win_trust_close(request* r) {
    if (r->own) WinHttpCloseHandle(r->own);
    if (r->engine) c32.free_engine(r->engine);
    if (r->roots) c32.close_store(r->roots, 0);
    if (r->wake) CloseHandle(r->wake);
    if (r->gone) CloseHandle(r->gone);
    r->own = NULL, r->engine = NULL, r->roots = NULL, r->wake = NULL, r->gone = NULL;
}

/* Closes the request's handle, `q`, unless trust_check or `attempt` has: they may both try, on
 * different threads. The close is made under `shut_mu`, so trust_check, finding one under way,
 * doesn't return, and let the request be sent, until it's made. WinHttpCloseHandle doesn't wait
 * for a callback under way, as a callback may call it. */
static void win_shut(request* r, HINTERNET q) {
    AcquireSRWLockExclusive(&r->shut_mu);
    if (!r->shut) {
        __atomic_store_n(&r->shut, 1, __ATOMIC_RELEASE);
        WinHttpCloseHandle(q);
    }
    ReleaseSRWLockExclusive(&r->shut_mu);
}

/* A call on the request `q`, `started` as WinHTTP took it, waited for if the session is
 * asynchronous, so `attempt` reads the same either way: it gives what the call gave once it's
 * done, the count the call gave in `*n`, and its error in GetLastError. `wake` was reset before
 * the call, as its callback may come before the call returns. If the program closes the stream
 * meanwhile, `stop` says so: the handle is closed here, which ends the call, and once WinHTTP is
 * done with it, and with the call's buffer, the call has failed. */
static BOOL win_wait(request* r, HINTERNET q, BOOL started, DWORD* n) {
    if (!started) return FALSE;
    HANDLE all[3] = {r->wake, r->gone, r->stop};
    BOOL ok = FALSE;
    DWORD e = ERROR_WINHTTP_OPERATION_CANCELLED;
    DWORD woke = WaitForMultipleObjects(r->stop ? 3 : 2, all, FALSE, INFINITE);
    if (woke == WAIT_OBJECT_0) {
        ok = r->async_ok, e = r->async_err;
        if (n) *n = r->async_n;
    } else if (woke == WAIT_OBJECT_0 + 2) {
        win_shut(r, q);
        WaitForSingleObject(r->gone, INFINITE);
    }
    /* Otherwise `gone`: the handle was closed with nothing to say how the call went. */
    SetLastError(ok ? 0 : e);
    return ok;
}

static BOOL w_send(request* r, HINTERNET q, LPCWSTR head, DWORD head_len, LPVOID body, DWORD body_len, DWORD total) {
    if (!r->own) return WinHttpSendRequest(q, head, head_len, body, body_len, total, 0);
    ResetEvent(r->wake);
    return win_wait(r, q, WinHttpSendRequest(q, head, head_len, body, body_len, total, (DWORD_PTR)r), NULL);
}

static BOOL w_write(request* r, HINTERNET q, LPCVOID p, DWORD n, DWORD* put) {
    if (!r->own) return WinHttpWriteData(q, p, n, put);
    ResetEvent(r->wake);
    return win_wait(r, q, WinHttpWriteData(q, p, n, NULL), put);
}

static BOOL w_receive(request* r, HINTERNET q) {
    if (!r->own) return WinHttpReceiveResponse(q, NULL);
    ResetEvent(r->wake);
    return win_wait(r, q, WinHttpReceiveResponse(q, NULL), NULL);
}

static BOOL w_available(request* r, HINTERNET q, DWORD* ready) {
    if (!r->own) return WinHttpQueryDataAvailable(q, ready);
    ResetEvent(r->wake);
    return win_wait(r, q, WinHttpQueryDataAvailable(q, NULL), ready);
}

static BOOL w_read(request* r, HINTERNET q, LPVOID p, DWORD n, DWORD* got) {
    if (!r->own) return WinHttpReadData(q, p, n, got);
    ResetEvent(r->wake);
    return win_wait(r, q, WinHttpReadData(q, p, n, NULL), got);
}

/* Whether the certificate of the connection the request is about to go over chains to one of its
 * own, for a server's use, with nothing else wrong that Windows finds in the chain, such as a
 * date. A request to http:// has none until it's redirected to https://. */
static int win_trusted(request* r, HINTERNET q) {
    PCCERT_CONTEXT cert = NULL;
    DWORD size = sizeof cert;
    if (!WinHttpQueryOption(q, WINHTTP_OPTION_SERVER_CERT_CONTEXT, &cert, &size) || !cert) return !r->https;
    PCCERT_CHAIN_CONTEXT chain = win_chain(r->engine, cert);
    int ok = chain && chain->TrustStatus.dwErrorStatus == CERT_TRUST_NO_ERROR;
    if (chain) c32.free_chain(chain);
    c32.free_cert(cert);
    return ok;
}

/* WinHTTP's calls for a request with `trust`, on a thread of WinHTTP's. SENDING_REQUEST comes as
 * it's about to be sent, its connection made, TLS and all, and again each time it's sent, for a
 * redirect too: unless the server's certificate is trusted, it closes the request, so nothing is
 * sent, and the call sending it fails. The others say a call on it finished, and HANDLE_CLOSING,
 * the last, that WinHTTP is done with it. */
static void CALLBACK trust_check(HINTERNET q, DWORD_PTR context, DWORD status, LPVOID info, DWORD info_len) {
    /* Never 0: the context is set before the callback is. */
    request* r = (request*)context;
    switch (status) {
    case WINHTTP_CALLBACK_STATUS_SENDING_REQUEST:
        if (win_trusted(r, q)) return;
        r->untrusted = 1;
        win_shut(r, q);
        return;
    case WINHTTP_CALLBACK_STATUS_HANDLE_CLOSING:
        /* The last use of `r` here: once it's set, `attempt` may go on and the request be freed. */
        SetEvent(r->gone);
        return;
    case WINHTTP_CALLBACK_STATUS_REQUEST_ERROR:
        r->async_ok = FALSE, r->async_err = ((WINHTTP_ASYNC_RESULT*)info)->dwError, r->async_n = 0;
        break;
    case WINHTTP_CALLBACK_STATUS_DATA_AVAILABLE:
    case WINHTTP_CALLBACK_STATUS_WRITE_COMPLETE:
        r->async_ok = TRUE, r->async_err = 0, r->async_n = *(DWORD*)info;
        break;
    case WINHTTP_CALLBACK_STATUS_READ_COMPLETE:
        r->async_ok = TRUE, r->async_err = 0, r->async_n = info_len;
        break;
    case WINHTTP_CALLBACK_STATUS_SENDREQUEST_COMPLETE:
    case WINHTTP_CALLBACK_STATUS_HEADERS_AVAILABLE:
        r->async_ok = TRUE, r->async_err = 0, r->async_n = 0;
        break;
    default:
        return;
    }
    SetEvent(r->wake);
}

/* One try at the request, from `t0`, its start, requiring HTTP/2 if `require_h2`. Gives 1 if the
 * server doesn't take HTTP/2 and the request may have HTTP/1.1, to be made again. If `*opener`,
 * this request is opening the connection to that host, and says so once it's answered. */
static int attempt(request* r, ULONGLONG deadline, LONGLONG t0, int require_h2, host_state** opener) {
    wchar_t* host = widen(r->host);
    wchar_t* target = widen(r->target);
    wchar_t* head = widen(r->head);
    wchar_t* method = widen(r->method);
    HINTERNET c = NULL, q = NULL;
    DWORD e = 0;
    int again = 0;
    /* whether trust_check is on the handle, and whether the stream's program may close it, which
     * it may unless the request has `trust` */
    int watched = 0, handed = 0;
    c = WinHttpConnect(r->own ? r->own : session, host, (INTERNET_PORT)r->port, 0);
    if (!c) goto failed;
    q = WinHttpOpenRequest(c, method, target, NULL, WINHTTP_NO_REFERER, WINHTTP_DEFAULT_ACCEPT_TYPES,
                           r->https ? WINHTTP_FLAG_SECURE : 0);
    if (!q) goto failed;
    if (r->trust) {
        /* trust_check has the request by the handle's context, which WinHttpSendRequest sets
         * again below. WinHTTP's own check still wants the name and the dates right, and
         * trust_check wants the roots. A request to http:// may not take the flag, and then a
         * redirect to https:// must pass the system's roots too, which is stricter, not looser. */
        DWORD_PTR context = (DWORD_PTR)r;
        DWORD off = WINHTTP_DISABLE_KEEP_ALIVE, flags = SECURITY_FLAG_IGNORE_UNKNOWN_CA;
        DWORD calls = WINHTTP_CALLBACK_STATUS_SENDING_REQUEST | WINHTTP_CALLBACK_FLAG_ALL_COMPLETIONS | WINHTTP_CALLBACK_FLAG_HANDLES;
        if (!WinHttpSetOption(q, WINHTTP_OPTION_CONTEXT_VALUE, &context, sizeof context)) goto failed;
        ResetEvent(r->gone);
        r->shut = 0;
        if (WinHttpSetStatusCallback(q, trust_check, calls, 0) == WINHTTP_INVALID_STATUS_CALLBACK) goto failed;
        watched = 1;
        if (!WinHttpSetOption(q, WINHTTP_OPTION_DISABLE_FEATURE, &off, sizeof off)) goto failed;
        if (!WinHttpSetOption(q, WINHTTP_OPTION_SECURITY_FLAGS, &flags, sizeof flags) && r->https) goto failed;
    }
    /* WinHTTP gives an empty POST or PUT its Content-Length 0, and the others none. */
    if (r->with_body && !r->body_len && strcmp(r->method, "POST") != 0 && strcmp(r->method, "PUT") != 0) {
        WinHttpAddRequestHeaders(q, L"Content-Length: 0", (DWORD)-1L, WINHTTP_ADDREQ_FLAG_ADD);
    }
    if (r->stream) {
        /* Closing the handle from the program's thread ends a call on it that's waiting here. With
         * `trust`, the program sets `stop` instead, and the handle is closed here (see win_wait). */
        stream_lock(r);
        int closed = __atomic_load_n(&r->cancel, __ATOMIC_ACQUIRE);
        if (!closed && !r->own) r->live = q, handed = 1;
        stream_unlock(r);
        if (closed) goto done;
        /* Its connection isn't kept, so closing the stream closes it, rather than WinHTTP keeping
         * it and reading on to the end of a body that may have none. */
        DWORD off = WINHTTP_DISABLE_KEEP_ALIVE;
        WinHttpSetOption(q, WINHTTP_OPTION_DISABLE_FEATURE, &off, sizeof off);
    }
    /* Its policy already keeps it from following one from https:// to http://. With none to
     * follow, a redirect is the response, as WinHTTP gives it under REDIRECT_POLICY_NEVER, and one
     * past the most fails with ERROR_WINHTTP_REDIRECT_FAILED. */
    if (r->follow == 0) {
        DWORD never = WINHTTP_OPTION_REDIRECT_POLICY_NEVER;
        if (!WinHttpSetOption(q, WINHTTP_OPTION_REDIRECT_POLICY, &never, sizeof never)) goto failed;
    } else {
        DWORD most = r->follow;
        if (!WinHttpSetOption(q, WINHTTP_OPTION_MAX_HTTP_AUTOMATIC_REDIRECTS, &most, sizeof most)) goto failed;
    }
    if (r->version != V_HTTP1) {
        /* Offered in the TLS handshake, so it's HTTP/1.1 on http://. Windows 10 1607 and later
         * have it. Where WinHTTP can't require it, HTTP/2 alone is checked when the response
         * comes. */
        DWORD flag = WINHTTP_PROTOCOL_FLAG_HTTP2, yes = TRUE;
        if (!WinHttpSetOption(q, WINHTTP_OPTION_ENABLE_HTTP_PROTOCOL, &flag, sizeof flag) && r->version == V_HTTP2_ONLY) {
            r->error = E_UNAVAILABLE;
            goto done;
        }
        if (require_h2) WinHttpSetOption(q, WINHTTP_OPTION_HTTP_PROTOCOL_REQUIRED, &yes, sizeof yes);
    }
    /* WinHttpSendRequest connects, makes the TLS handshake, whose reads wait the receive timeout,
     * and sends the request, so the connect limit is for all of it but the sending (CLX-502). A
     * read limit, if shorter, is set here too: set only once the request was sent, below, it
     * didn't take, and a server that never answered was waited for the whole time. */
    int t = (int)left(deadline);
    int conn = r->connect_ms && r->connect_ms < (cx_u32)t ? (int)r->connect_ms : t;
    int recv = r->read_ms && r->read_ms < (cx_u32)conn ? (int)r->read_ms : conn;
    if (!WinHttpSetTimeouts(q, conn, conn, t, recv)) goto failed;
    DWORD ms = (DWORD)recv;
    if (!WinHttpSetOption(q, WINHTTP_OPTION_RECEIVE_RESPONSE_TIMEOUT, &ms, sizeof ms)) goto failed;
    /* A body from a file is written after the head, in parts (CLX-546), with its length given
     * here, or over 4 GiB, which a DWORD can't hold, as a Content-Length header. */
    int upload = r->from_path && r->body_len;
    DWORD total = (DWORD)r->body_len;
    if (upload && r->body_len > 0xFFFFFFFFull) {
        char cl[48];
        snprintf(cl, sizeof cl, "Content-Length: %llu", (unsigned long long)r->body_len);
        wchar_t* wl = widen(cl);
        BOOL added = WinHttpAddRequestHeaders(q, wl, (DWORD)-1L, WINHTTP_ADDREQ_FLAG_ADD);
        free(wl);
        if (!added) goto failed;
        total = WINHTTP_IGNORE_REQUEST_TOTAL_LENGTH;
    }
    for (cx_u32 sends = 0;; sends++) {
        /* The head's lines are the handle's from the first send, so a second sends none again. */
        int lines = head[0] && sends == 0;
        int body = !upload || sends == 0 || win_keeps_body(q);
        if (!w_send(r, q, lines ? head : WINHTTP_NO_ADDITIONAL_HEADERS, lines ? (DWORD)-1L : 0, upload ? WINHTTP_NO_REQUEST_DATA : r->body,
                    upload ? 0 : (DWORD)r->body_len, body ? total : 0)) {
            goto failed;
        }
        r->connected = 1;
        if (upload && body) {
            int w = win_write_file(r, q, deadline);
            if (w < 0) goto failed;
            if (w) {
                r->error = w == E_TIMEOUT ? timed_out(r) : w;
                goto done;
            }
        }
        ms = read_left(r, deadline);
        WinHttpSetOption(q, WINHTTP_OPTION_RECEIVE_RESPONSE_TIMEOUT, &ms, sizeof ms);
        WinHttpSetOption(q, WINHTTP_OPTION_RECEIVE_TIMEOUT, &ms, sizeof ms);
        if (w_receive(r, q)) break;
        /* WinHTTP doesn't hold a body written in parts, so a redirect that keeps it (307, 308) is
         * ERROR_WINHTTP_RESEND_REQUEST: the request goes again, to where the redirect points, the
         * file read from its start. One that makes it a GET (301, 302 or 303) sends no body. */
        if (!upload || GetLastError() != ERROR_WINHTTP_RESEND_REQUEST || sends >= r->follow) goto failed;
    }
    if (*opener) {
        host_release(*opener, 1);
        *opener = NULL;
    }
    /* WinHTTP writes an HTTP/2 response's status line as HTTP/1.1's, so the protocol it used
     * says which it was. */
    DWORD used = 0, size = sizeof used;
    if (WinHttpQueryOption(q, WINHTTP_OPTION_HTTP_PROTOCOL_USED, &used, &size) && (used & WINHTTP_PROTOCOL_FLAG_HTTP2)) {
        r->used = 20;
    } else {
        wchar_t version[16] = {0};
        size = sizeof version - sizeof(wchar_t);
        r->used = 11;
        if (WinHttpQueryHeaders(q, WINHTTP_QUERY_VERSION, WINHTTP_HEADER_NAME_BY_INDEX, version, &size, WINHTTP_NO_HEADER_INDEX) &&
            wcscmp(version, L"HTTP/1.0") == 0) {
            r->used = 10;
        }
    }
    if (r->version == V_HTTP2_ONLY && r->used != 20) {
        r->error = E_PROTOCOL;
        goto done;
    }
    DWORD status = 0;
    size = sizeof status;
    if (!WinHttpQueryHeaders(q, WINHTTP_QUERY_STATUS_CODE | WINHTTP_QUERY_FLAG_NUMBER, WINHTTP_HEADER_NAME_BY_INDEX, &status,
                             &size, WINHTTP_NO_HEADER_INDEX)) {
        goto failed;
    }
    r->status = status;
    /* WinHTTP gives an HTTP/2 response a reason phrase of its own, which the server didn't send. */
    size = 0;
    r->reason.len = 0;
    if (r->used != 20) WinHttpQueryHeaders(q, WINHTTP_QUERY_STATUS_TEXT, WINHTTP_HEADER_NAME_BY_INDEX, NULL, &size, WINHTTP_NO_HEADER_INDEX);
    if (r->used != 20 && GetLastError() == ERROR_INSUFFICIENT_BUFFER && size) {
        wchar_t* w = malloc(size + sizeof(wchar_t));
        if (!w) cx_panic_capacity();
        if (WinHttpQueryHeaders(q, WINHTTP_QUERY_STATUS_TEXT, WINHTTP_HEADER_NAME_BY_INDEX, w, &size, WINHTTP_NO_HEADER_INDEX)) {
            /* Each byte as the UTF-16 unit of the same number, as with the headers below. */
            int wn = (int)(size / sizeof(wchar_t));
            int n = WideCharToMultiByte(CP_UTF8, 0, w, wn, NULL, 0, NULL, NULL);
            if (n > 0 && grow(&r->reason, (size_t)n)) {
                WideCharToMultiByte(CP_UTF8, 0, w, wn, r->reason.p, n, NULL, NULL);
                r->reason.len = (size_t)n;
            }
        }
        free(w);
    }
    size = 0;
    WinHttpQueryHeaders(q, WINHTTP_QUERY_RAW_HEADERS_CRLF, WINHTTP_HEADER_NAME_BY_INDEX, NULL, &size, WINHTTP_NO_HEADER_INDEX);
    if (GetLastError() == ERROR_INSUFFICIENT_BUFFER && size) {
        wchar_t* w = malloc(size + sizeof(wchar_t));
        if (!w) cx_panic_capacity();
        if (WinHttpQueryHeaders(q, WINHTTP_QUERY_RAW_HEADERS_CRLF, WINHTTP_HEADER_NAME_BY_INDEX, w, &size, WINHTTP_NO_HEADER_INDEX)) {
            /* WinHTTP gives each byte of the headers as the UTF-16 unit of the same number, so
             * this is the Latin-1 reading, in UTF-8. */
            int wn = (int)(size / sizeof(wchar_t));
            int n = WideCharToMultiByte(CP_UTF8, 0, w, wn, NULL, 0, NULL, NULL);
            if (n > 0 && grow(&r->raw, (size_t)n)) {
                WideCharToMultiByte(CP_UTF8, 0, w, wn, r->raw.p, n, NULL, NULL);
                r->raw.len = (size_t)n;
            }
        }
        free(w);
    }
    if (!tidy_headers(r, 0)) cx_panic_capacity();
    if ((r->error = file_open(r, r->status)) != 0) goto done;
    note_progress(r);
    if (r->stream) {
        /* The timeout was for the headers. The body comes for as long as the server sends it,
         * which for an event stream is until one side closes it. */
        stream_head(r);
        ms = 0;
        WinHttpSetOption(q, WINHTTP_OPTION_RECEIVE_TIMEOUT, &ms, sizeof ms);
        char chunk[65536];
        for (;;) {
            stream_lock(r);
            while (r->data.len >= STREAM_KEEP && !__atomic_load_n(&r->cancel, __ATOMIC_ACQUIRE)) stream_sleep(r, FOREVER);
            stream_unlock(r);
            if (__atomic_load_n(&r->cancel, __ATOMIC_ACQUIRE)) break;
            /* WinHttpQueryDataAvailable waits until some of the body has come and says how much,
             * and that much is read, so a small part of an event stream is given as it comes
             * rather than once more has come after it. 0 is the end. */
            DWORD ready = 0, got = 0;
            if (!w_available(r, q, &ready)) {
                if (__atomic_load_n(&r->cancel, __ATOMIC_ACQUIRE)) break;
                goto failed;
            }
            if (ready == 0) break;
            if (!w_read(r, q, chunk, ready < sizeof chunk ? ready : (DWORD)sizeof chunk, &got)) {
                if (__atomic_load_n(&r->cancel, __ATOMIC_ACQUIRE)) break;
                goto failed;
            }
            if (got == 0) break;
            stream_add(r, chunk, got);
        }
        /* Unless the handle is closed: by the program, as it closed the stream, or, with `trust`,
         * here as it did. */
        stream_lock(r);
        if (r->own ? !__atomic_load_n(&r->shut, __ATOMIC_ACQUIRE) : r->live == q) win_times(r, q, t0);
        stream_unlock(r);
        goto done;
    }
    for (;;) {
        if (GetTickCount64() >= deadline) {
            r->error = E_TIMEOUT;
            break;
        }
        ms = read_left(r, deadline);
        WinHttpSetOption(q, WINHTTP_OPTION_RECEIVE_TIMEOUT, &ms, sizeof ms);
        if (r->to_path) {
            /* To the file, through a buffer that's used again (CLX-356). */
            char chunk[65536];
            DWORD got = 0;
            if (!w_read(r, q, chunk, (DWORD)sizeof chunk, &got)) goto failed;
            if (got == 0) break;
            if ((r->error = body_take(r, chunk, got)) != 0) break;
            continue;
        }
        size_t want = r->limit - r->data.len + 1;
        if (want > 65536) want = 65536;
        if (!grow(&r->data, want)) cx_panic_capacity();
        DWORD got = 0;
        if (!w_read(r, q, r->data.p + r->data.len, (DWORD)want, &got)) goto failed;
        if (got == 0) break;
        r->data.len += got;
        note_progress(r);
        if (r->data.len > r->limit) {
            r->error = E_TOO_LONG;
            break;
        }
    }
    win_times(r, q, t0);
    goto done;
failed:
    e = GetLastError();
    if (e == ERROR_WINHTTP_HTTP_PROTOCOL_MISMATCH && r->version == V_HTTP2) {
        again = 1;
    } else {
        r->error = win_error(e), r->code = (cx_i32)e;
        if (r->error == E_TIMEOUT) r->error = timed_out(r);
    }
done:
    if (r->untrusted) {
        /* trust_check closed it, as the server's certificate isn't trusted, whatever the call
         * that was sending it then said. */
        q = NULL;
        r->error = E_TLS, r->code = 0;
    }
    if (q && watched) {
        /* Unless it was closed on `stop` already. */
        win_shut(r, q);
        q = NULL;
    }
    if (q && handed) {
        /* Unless the program closed it already. */
        stream_lock(r);
        if (r->live != q) q = NULL;
        r->live = NULL;
        stream_unlock(r);
    }
    if (q) WinHttpCloseHandle(q);
    /* Closed now, by whichever closed it, but WinHTTP may still call trust_check about it, with
     * `r`, until HANDLE_CLOSING. */
    if (watched) WaitForSingleObject(r->gone, INFINITE);
    if (c) WinHttpCloseHandle(c);
    free(host), free(target), free(head), free(method);
    return again;
}

static void run(request* r) {
    once(&session_state, session_open);
    if (!session) {
        r->error = E_OS, r->code = (cx_i32)GetLastError();
        return;
    }
    if (r->trust) {
        if (r->stream && !r->stop) {
            r->error = E_OS;
            return;
        }
        int e = win_trust_open(r);
        if (e) {
            win_trust_close(r);
            r->error = e;
            return;
        }
    }
    LARGE_INTEGER t0;
    QueryPerformanceCounter(&t0);
    ULONGLONG deadline = GetTickCount64() + r->timeout_ms;
    /* Over http:// it's HTTP/1.1, with connections side by side. */
    int opening = 0;
    host_state* h = r->version != V_HTTP1 && r->https ? host_wait(r, deadline, &opening) : NULL;
    host_state* opener = opening ? h : NULL;
    int require = r->version == V_HTTP2_ONLY || (h && !host_h1(h));
    if (attempt(r, deadline, t0.QuadPart, require, &opener)) {
        host_mark_h1(h);
        if (opener) host_release(opener, 0);
        opener = NULL;
        attempt(r, deadline, t0.QuadPart, 0, &opener);
    }
    if (opener) host_release(opener, 0);
    win_trust_close(r);
}

#elif defined(CX_IOS)

/* --- iOS: URLSession ----------------------------------------------------------------------- *
 *
 * iOS has no libcurl, so requests go through URLSession, the system's own client, which checks
 * certificates as the system does, and keeps connections and speaks HTTP/2 over TLS by itself
 * (CLX-410). This part of the file is Objective-C, which the compiler builds it as for iOS, and
 * links Foundation itself, so an app needs nothing more. Every request is a data task on one
 * session, or on one of its own for a request with `trust`, whose delegate, on a queue of its
 * own, gathers the response and finishes the request
 * as the transfer threads do on Linux and macOS: `done_cond` says when one has.
 *
 * URLSession decides some things itself. It always sends Accept, Accept-Language and
 * Accept-Encoding, so Accept-Encoding is `identity` unless the caller gives one, and the body
 * comes as the server sent it; the other two are URLSession's unless the caller gives them. It
 * picks HTTP/1.1 or HTTP/2 over TLS by ALPN for Http1 too, and HTTP/3 where a server offers it;
 * it has no h2c, so Http2Only on http:// is Unavailable, as on Windows. The headers come as
 * URLSession read them, one line for each name. */

__asm__(".linker_option \"-framework\", \"Foundation\"");
/* For a request with `trust`: SecTrust, whose anchors are its certificates (CLX-707). */
__asm__(".linker_option \"-framework\", \"Security\"");

static pthread_mutex_t done_lock = PTHREAD_MUTEX_INITIALIZER;
static pthread_cond_t done_cond = PTHREAD_COND_INITIALIZER;

static void transfer_done(request* r) {
    file_end(r);
    pthread_mutex_lock(&done_lock);
    __atomic_store_n(&r->state, 1, __ATOMIC_SEQ_CST);
    if (r->stream) stream_tell(r);
    else request_tell(r);
    pthread_cond_broadcast(&done_cond);
    pthread_mutex_unlock(&done_lock);
}

/* The certificates in `trust`, each in DER after its length in 3 bytes, for SecTrust to take as its
 * anchors, or NULL if one can't be read as a certificate. */
static CFMutableArrayRef trust_anchors(const cx_u8* trust, size_t trust_len) {
    CFMutableArrayRef anchors = CFArrayCreateMutable(NULL, 0, &kCFTypeArrayCallBacks);
    if (!anchors) cx_panic_capacity();
    for (size_t at = 0; at + 3 <= trust_len;) {
        size_t n = (size_t)trust[at] << 16 | (size_t)trust[at + 1] << 8 | trust[at + 2];
        at += 3;
        CFDataRef der = n <= trust_len - at ? CFDataCreate(NULL, trust + at, (CFIndex)n) : NULL;
        SecCertificateRef cert = der ? SecCertificateCreateWithData(NULL, der) : NULL;
        if (der) CFRelease(der);
        if (!cert) {
            CFRelease(anchors);
            return NULL;
        }
        CFArrayAppendValue(anchors, cert);
        CFRelease(cert);
        at += n;
    }
    return anchors;
}

/* What an NSURLErrorDomain code means to std.http. */
static int url_error(NSInteger e) {
    switch (e) {
    case NSURLErrorBadURL:
    case NSURLErrorUnsupportedURL: return E_BAD_URL;
    case NSURLErrorCannotFindHost:
    case NSURLErrorDNSLookupFailed: return E_RESOLVE;
    case NSURLErrorCannotConnectToHost:
    case NSURLErrorNotConnectedToInternet:
    case NSURLErrorInternationalRoamingOff:
    case NSURLErrorDataNotAllowed: return E_CONNECT;
    case NSURLErrorTimedOut: return E_TIMEOUT;
    case NSURLErrorSecureConnectionFailed:
    case NSURLErrorServerCertificateHasBadDate:
    case NSURLErrorServerCertificateUntrusted:
    case NSURLErrorServerCertificateHasUnknownRoot:
    case NSURLErrorServerCertificateNotYetValid:
    case NSURLErrorClientCertificateRejected:
    case NSURLErrorClientCertificateRequired: return E_TLS;
    case NSURLErrorDataLengthExceedsMaximum: return E_TOO_LONG;
    case NSURLErrorNetworkConnectionLost:
    case NSURLErrorBadServerResponse:
    case NSURLErrorCannotParseResponse:
    case NSURLErrorZeroByteResource:
    case NSURLErrorCannotDecodeRawData:
    case NSURLErrorCannotDecodeContentData:
    case NSURLErrorHTTPTooManyRedirects:
    case NSURLErrorRedirectToNonExistentLocation: return E_PROTOCOL;
    default: return E_OS;
    }
}

/* Nanoseconds from `start` to `at`, or 0 for a step that wasn't taken. */
static cx_u64 since(NSDate* start, NSDate* at) {
    if (!start || !at) return 0;
    NSTimeInterval s = [at timeIntervalSinceDate:start];
    return s > 0 ? (cx_u64)(s * 1e9) : 0;
}

@interface CxSessionDelegate : NSObject <NSURLSessionDataDelegate>
@end

/* Each running task's request, by the task's address, used only on the session's queue. Not by
 * its identifier, as a request with `trust` has a session of its own, whose identifiers start
 * again (CLX-707). */
static NSMutableDictionary* running_tasks;

static NSValue* task_key(NSURLSessionTask* task) {
    return [NSValue valueWithPointer:task];
}

static request* task_request(NSURLSessionTask* task) {
    NSValue* v = running_tasks[task_key(task)];
    return v ? (request*)v.pointerValue : NULL;
}

/* The session most requests go on, and the queue every session's delegate is called on. */
static NSURLSession* http_session;
static NSOperationQueue* http_queue;
static cx_u32 session_state;

/* Ends the request with `error`, which the task's completion then keeps. */
static void task_fail(NSURLSessionTask* task, request* r, int error) {
    if (!r->error) r->error = error;
    [task cancel];
}

@implementation CxSessionDelegate

- (void)URLSession:(NSURLSession*)session
              dataTask:(NSURLSessionDataTask*)task
    didReceiveResponse:(NSURLResponse*)response
     completionHandler:(void (^)(NSURLSessionResponseDisposition))done {
    request* r = task_request(task);
    if (r && [response isKindOfClass:[NSHTTPURLResponse class]]) {
        NSHTTPURLResponse* http = (NSHTTPURLResponse*)response;
        r->status = (cx_u32)http.statusCode;
        r->raw.len = 0;
        for (NSString* name in http.allHeaderFields) {
            NSString* line = [NSString stringWithFormat:@"%@: %@\r\n", name, http.allHeaderFields[name]];
            const char* text = line.UTF8String;
            if (text && !add(&r->raw, text, strlen(text))) cx_panic_capacity();
        }
        long long length = response.expectedContentLength;
        r->sized = 1;
        int e = file_open(r, r->status);
        if (e) {
            task_fail(task, r, e);
        } else if (r->file_state == 1 && length >= 0) {
            length += (long long)r->file_base;
        }
        __atomic_store_n(&r->expected, length >= 0 && !r->is_head ? (cx_u64)length + 1 : 0, __ATOMIC_RELAXED);
        if (r->stream) {
            /* URLSession says which HTTP it was only in the task's metrics, once it's done. */
            r->used = 11;
            if (!tidy_headers(r, 0)) cx_panic_capacity();
            stream_head(r);
        }
    }
    done(NSURLSessionResponseAllow);
}

- (void)URLSession:(NSURLSession*)session dataTask:(NSURLSessionDataTask*)task didReceiveData:(NSData*)data {
    request* r = task_request(task);
    if (!r || r->error) return;
    if (r->stream) {
        /* URLSession has no way to make the server wait, short of suspending the task, so what
         * comes is kept until the program takes it. */
        [data enumerateByteRangesUsingBlock:^(const void* bytes_at, NSRange range, BOOL* stop) {
            stream_add(r, bytes_at, range.length);
        }];
        return;
    }
    if (r->to_path) {
        __block int failed = 0;
        [data enumerateByteRangesUsingBlock:^(const void* bytes_at, NSRange range, BOOL* stop) {
            failed = body_take(r, bytes_at, range.length);
            if (failed) *stop = YES;
        }];
        if (failed) task_fail(task, r, failed);
        return;
    }
    __block int too_long = 0;
    [data enumerateByteRangesUsingBlock:^(const void* bytes_at, NSRange range, BOOL* stop) {
        if (r->data.len + range.length > r->limit) {
            too_long = 1;
            *stop = YES;
        } else if (!add(&r->data, bytes_at, range.length)) {
            cx_panic_capacity();
        }
    }];
    if (too_long) task_fail(task, r, E_TOO_LONG);
    else __atomic_store_n(&r->received, (cx_u64)r->data.len, __ATOMIC_RELAXED);
}

/* Up to as many redirects as the request follows, and never from https:// to http://, as libcurl
 * and WinHTTP are told. With none to follow, nil makes the redirect the response, its body and all
 * (CLX-512). The method goes on as the Fetch standard says, as on the other systems: a 303 is a
 * GET, unless it was a HEAD, and so is a 301 or 302 after a POST, each with no body; any other
 * keeps its method and body. */
- (void)URLSession:(NSURLSession*)session
                          task:(NSURLSessionTask*)task
    willPerformHTTPRedirection:(NSHTTPURLResponse*)response
                    newRequest:(NSURLRequest*)next
             completionHandler:(void (^)(NSURLRequest*))done {
    request* r = task_request(task);
    if (r && r->follow == 0) {
        done(nil);
        return;
    }
    int downgrade = r && r->https && ![next.URL.scheme.lowercaseString isEqualToString:@"https"];
    if (r && ((cx_u32)++r->redirects > r->follow || downgrade)) {
        task_fail(task, r, E_PROTOCOL);
        done(nil);
        return;
    }
    if (!r) {
        done(next);
        return;
    }
    NSInteger code = response.statusCode;
    int post = strcmp(r->method, "POST") == 0;
    int to_get = (code == 303 && !r->is_head) || ((code == 301 || code == 302) && post);
    NSMutableURLRequest* q = [[next mutableCopy] autorelease];
    q.HTTPMethod = to_get ? @"GET" : [NSString stringWithUTF8String:r->method];
    if (r->from_path) {
        /* An upload task doesn't send its file again after a redirect, so a request that keeps its
         * body (307, 308) reads it from the start as a stream, with its Content-Length so it isn't
         * sent chunked, and a GET has none (CLX-546). */
        q.HTTPBody = nil;
        q.HTTPBodyStream = to_get ? nil : [NSInputStream inputStreamWithFileAtPath:[NSString stringWithUTF8String:r->from_path]];
        [q setValue:to_get ? nil : [NSString stringWithFormat:@"%llu", (unsigned long long)r->body_len] forHTTPHeaderField:@"Content-Length"];
    } else {
        q.HTTPBody = to_get || !r->with_body ? nil : [NSData dataWithBytes:r->body ? (const void*)r->body : "" length:r->body_len];
    }
    done(q);
}

/* A body from a file read again from its start, when URLSession has to send a stream's body once
 * more, as on a connection that closed before it took it (CLX-546). */
- (void)URLSession:(NSURLSession*)session task:(NSURLSessionTask*)task needNewBodyStream:(void (^)(NSInputStream*))done {
    request* r = task_request(task);
    done(r && r->from_path ? [NSInputStream inputStreamWithFileAtPath:[NSString stringWithUTF8String:r->from_path]] : nil);
}

- (void)URLSession:(NSURLSession*)session task:(NSURLSessionTask*)task didFinishCollectingMetrics:(NSURLSessionTaskMetrics*)metrics {
    request* r = task_request(task);
    NSURLSessionTaskTransactionMetrics* t = metrics.transactionMetrics.lastObject;
    if (!r || !t) return;
    NSString* protocol = t.networkProtocolName.lowercaseString;
    /* A stream's version was given with its headers, which the program may be reading. */
    if (!r->stream) {
        r->used = [protocol isEqualToString:@"h2"] ? 20 : [protocol isEqualToString:@"h3"] ? 30 : [protocol isEqualToString:@"http/1.0"] ? 10 : 11;
    }
    r->reused = t.reusedConnection;
    NSDate* start = t.fetchStartDate;
    if (!r->reused) {
        r->times[T_RESOLVE] = since(start, t.domainLookupEndDate);
        r->times[T_CONNECT] = since(start, t.secureConnectionStartDate ? t.secureConnectionStartDate : t.connectEndDate);
        if (r->https) r->times[T_TLS] = since(start, t.secureConnectionEndDate);
    }
    r->times[T_FIRST_BYTE] = since(start, t.responseStartDate ? t.responseStartDate : t.responseEndDate);
    r->times[T_TOTAL] = since(start, t.responseEndDate);
    /* Each step ends no sooner than the one before, as the other systems give them, though
     * URLSession can leave a step out. */
    cx_u64 before = 0;
    for (int i = 0; i < T_COUNT; i++) {
        if (r->times[i] == 0) continue;
        if (r->times[i] < before) r->times[i] = before;
        before = r->times[i];
    }
}

/* A request with `trust` is on a session of its own (see `transfer`), where the server's
 * certificate must chain to one of its certificates, and to no other root, with its name and
 * dates right, as SecTrust checks them. Otherwise the request fails with Tls before anything is
 * sent (CLX-707). URLSession asks for each connection's, a redirect's to another host included.
 * Other challenges, and the shared session's, are URLSession's own to handle. */
- (void)URLSession:(NSURLSession*)session
                   task:(NSURLSessionTask*)task
    didReceiveChallenge:(NSURLAuthenticationChallenge*)challenge
      completionHandler:(void (^)(NSURLSessionAuthChallengeDisposition, NSURLCredential*))done {
    NSURLProtectionSpace* space = challenge.protectionSpace;
    if (session == http_session || ![space.authenticationMethod isEqualToString:NSURLAuthenticationMethodServerTrust]) {
        done(NSURLSessionAuthChallengePerformDefaultHandling, nil);
        return;
    }
    request* r = task_request(task);
    SecTrustRef trust = space.serverTrust;
    /* Nothing is fetched, an intermediate or a revocation, as on the other systems, so the check
     * doesn't wait on the network on the queue every request's calls share. */
    if (r && r->anchors && trust && SecTrustSetAnchorCertificates(trust, (CFArrayRef)r->anchors) == errSecSuccess &&
        SecTrustSetAnchorCertificatesOnly(trust, true) == errSecSuccess && SecTrustSetNetworkFetchAllowed(trust, false) == errSecSuccess &&
        SecTrustEvaluateWithError(trust, NULL)) {
        done(NSURLSessionAuthChallengeUseCredential, [NSURLCredential credentialForTrust:trust]);
        return;
    }
    if (r) task_fail(task, r, E_TLS);
    done(NSURLSessionAuthChallengeCancelAuthenticationChallenge, nil);
}

- (void)URLSession:(NSURLSession*)session task:(NSURLSessionTask*)task didCompleteWithError:(NSError*)error {
    /* A request's own session has no more to do. */
    if (session != http_session) [session finishTasksAndInvalidate];
    request* r = task_request(task);
    if (!r) return;
    [running_tasks removeObjectForKey:task_key(task)];
    if (r->error) {
        /* a limit or a rule of this file's, which cancelled it */
    } else if (error) {
        int e = [error.domain isEqualToString:NSURLErrorDomain] ? url_error(error.code) : E_OS;
        r->error = e, r->code = (cx_i32)error.code;
    } else if (r->stream) {
        /* its headers were taken as they came, and the program may be reading them */
    } else if (r->version == V_HTTP2_ONLY && r->used != 20) {
        r->error = E_PROTOCOL;
    } else if (!tidy_headers(r, 0)) {
        cx_panic_capacity();
    }
    transfer_done(r);
}

@end

static void session_open(void) {
    @autoreleasepool {
        NSURLSessionConfiguration* c = [NSURLSessionConfiguration ephemeralSessionConfiguration];
        /* No proxy, cookie, cache or credential store, as the other systems' clients have none. */
        c.connectionProxyDictionary = @{};
        c.HTTPCookieStorage = nil;
        c.HTTPShouldSetCookies = NO;
        c.URLCache = nil;
        c.URLCredentialStorage = nil;
        c.requestCachePolicy = NSURLRequestReloadIgnoringLocalCacheData;
        c.timeoutIntervalForRequest = 24 * 3600;
        c.timeoutIntervalForResource = 24 * 3600;
        c.HTTPMaximumConnectionsPerHost = 16;
        http_queue = [[NSOperationQueue alloc] init];
        http_queue.maxConcurrentOperationCount = 1;
        running_tasks = [[NSMutableDictionary alloc] init];
        http_session = [[NSURLSession sessionWithConfiguration:c delegate:[[[CxSessionDelegate alloc] init] autorelease]
                                                 delegateQueue:http_queue] retain];
    }
}

/* Starts the request on the session. Its whole time is `timeout_ms`, after which it's cancelled. */
static int transfer(request* r) {
    once(&session_state, session_open);
    r->started = 2;
    @autoreleasepool {
        NSURL* url = [NSURL URLWithString:[NSString stringWithUTF8String:r->url]];
        if (!url) {
            r->error = E_BAD_URL;
            transfer_done(r);
            return 1;
        }
        NSMutableURLRequest* q = [NSMutableURLRequest requestWithURL:url];
        q.HTTPMethod = [NSString stringWithUTF8String:r->method];
        /* URLSession's request timeout is the longest wait for anything to come, the connection
         * included, so it's the read limit; there's no connect limit of its own (CLX-502). */
        q.timeoutInterval = r->read_ms ? r->read_ms / 1000.0 : 24 * 3600;
        q.HTTPShouldHandleCookies = NO;
        if (r->with_body && !r->from_path) q.HTTPBody = [NSData dataWithBytes:r->body ? (const void*)r->body : "" length:r->body_len];
        for (char* line = r->head; *line;) {
            char* next = strstr(line, "\r\n");
            if (!next) break;
            char* colon = memchr(line, ':', (size_t)(next - line));
            if (colon) {
                NSString* name = [[[NSString alloc] initWithBytes:line length:(NSUInteger)(colon - line) encoding:NSUTF8StringEncoding] autorelease];
                const char* v = colon + 1;
                while (v < next && (*v == ' ' || *v == '\t')) v++;
                NSString* value = [[[NSString alloc] initWithBytes:v length:(NSUInteger)(next - v) encoding:NSUTF8StringEncoding] autorelease];
                if (name && value) [q addValue:value forHTTPHeaderField:name];
            }
            line = next + 2;
        }
        if (!has_header(r->head, "user-agent")) [q setValue:@"Calx" forHTTPHeaderField:@"User-Agent"];
        if (!has_header(r->head, "accept-encoding")) [q setValue:@"identity" forHTTPHeaderField:@"Accept-Encoding"];
        /* A body from a file is an upload task's, which URLSession reads from the file as it sends
         * it, with its Content-Length (CLX-546). The task is a data task too, so the delegate
         * takes its response as any other's. */
        NSURLSession* s = http_session;
        if (r->trust) {
            /* Its certificates, as SecTrust's anchors, and a session of its own, so no connection
             * or TLS session is shared with a request that trusts other roots (CLX-707). */
            r->anchors = trust_anchors(r->trust, r->trust_len);
            if (!r->anchors) {
                r->error = E_TLS;
                transfer_done(r);
                return 1;
            }
            s = [NSURLSession sessionWithConfiguration:http_session.configuration delegate:http_session.delegate delegateQueue:http_queue];
            r->session = [s retain];
        }
        NSURLSessionDataTask* task =
            r->from_path ? [s uploadTaskWithRequest:q fromFile:[NSURL fileURLWithPath:[NSString stringWithUTF8String:r->from_path]]]
                         : [s dataTaskWithRequest:q];
        cx_u32 timeout_ms = r->timeout_ms;
        if (r->stream) r->task = [task retain];
        [http_queue addOperationWithBlock:^{
            running_tasks[task_key(task)] = [NSValue valueWithPointer:r];
            [task resume];
        }];
        /* A stream's timeout is for its headers. */
        dispatch_after(dispatch_time(DISPATCH_TIME_NOW, (int64_t)timeout_ms * NSEC_PER_MSEC), dispatch_get_global_queue(QOS_CLASS_UTILITY, 0), ^{
            [http_queue addOperationWithBlock:^{
                request* still = task_request(task);
                if (still && !(still->stream && __atomic_load_n(&still->head_ready, __ATOMIC_ACQUIRE))) task_fail(task, still, E_TIMEOUT);
            }];
        });
    }
    return 1;
}

/* Never reached on iOS, where every request goes to the session. */
static void run(request* r) {
    r->error = E_UNAVAILABLE;
}

#else

/* --- Linux and macOS: libcurl, loaded at run time ------------------------------------------ */

/* libcurl's options and infos, by the numbers its ABI gives them. */
enum {
    O_WRITEDATA = 10001, O_URL = 10002, O_PROXY = 10004, O_POSTFIELDS = 10015, O_USERAGENT = 10018,
    O_HTTPHEADER = 10023, O_HEADERDATA = 10029, O_CUSTOMREQUEST = 10036, O_PRIVATE = 10103, O_WRITEFUNCTION = 20011,
    O_HEADERFUNCTION = 20079, O_NOBODY = 44, O_POST = 47, O_FOLLOWLOCATION = 52, O_MAXREDIRS = 68, O_HTTPGET = 80,
    O_HTTP_VERSION = 84, O_NOSIGNAL = 99, O_TIMEOUT_MS = 155, O_CONNECTTIMEOUT_MS = 156, O_POSTREDIR = 161, O_PROTOCOLS = 181,
    O_REDIR_PROTOCOLS = 182, O_PIPEWAIT = 237, O_READDATA = 10009, O_READFUNCTION = 20012, O_SEEKFUNCTION = 20167,
    O_SEEKDATA = 10168, O_OPENSOCKETFUNCTION = 20163, O_OPENSOCKETDATA = 10164, O_FRESH_CONNECT = 74, O_FORBID_REUSE = 75,
    O_POSTFIELDSIZE_LARGE = 30120, O_CAINFO = 10065, O_CAPATH = 10097, O_CAINFO_BLOB = 40309, M_PIPELINING = 3,
    I_RESPONSE_CODE = 0x200002, I_NUM_CONNECTS = 0x200000 + 26, I_PRIVATE = 0x100000 + 21,
    I_PRETRANSFER_T = 0x600000 + 53, I_PRETRANSFER = 0x300000 + 6, I_SIZE_UPLOAD_T = 0x600000 + 7,
    /* In microseconds, from libcurl 7.61; before, in seconds, as doubles. */
    I_NAMELOOKUP_T = 0x600000 + 51, I_CONNECT_T = 0x600000 + 52, I_STARTTRANSFER_T = 0x600000 + 54, I_TOTAL_T = 0x600000 + 50,
    I_APPCONNECT_T = 0x600000 + 56, I_NAMELOOKUP = 0x300000 + 4, I_CONNECT = 0x300000 + 5, I_STARTTRANSFER = 0x300000 + 17,
    I_TOTAL = 0x300000 + 3, I_APPCONNECT = 0x300000 + 33
};
/* CURL_HTTP_VERSION_1_1, _2TLS and _2_PRIOR_KNOWLEDGE; CURLPIPE_MULTIPLEX; CURL_VERSION_HTTP2;
 * CURLFOLLOW_OBEYCODE, which a libcurl older than 8.13 takes as 1, to follow; CURL_REDIR_POST_301
 * and _302. */
enum { CV_1_1 = 2, CV_2TLS = 4, CV_2_PRIOR = 5, PIPE_MULTIPLEX = 2, F_HTTP2 = 1 << 16, FOLLOW_OBEYCODE = 2, REDIR_POST_301_302 = 3 };

/* curl_waitfd and CURLMsg, as multi.h lays them out. */
typedef struct {
    int fd;
    short events, revents;
} curl_waitfd;
typedef struct {
    int msg; /* 1, CURLMSG_DONE: the transfer finished */
    void* easy;
    union {
        void* whatever;
        int result;
    } data;
} curl_msg;
/* The start of curl_version_info_data, which every libcurl has. */
typedef struct {
    int age;
    const char* version;
    unsigned version_num;
    const char* host;
    int features;
} curl_version;

typedef struct curl_slist curl_slist;
static struct {
    void* (*easy_init)(void);
    int (*easy_setopt)(void*, int, ...);
    int (*easy_perform)(void*);
    int (*easy_getinfo)(void*, int, ...);
    void (*easy_cleanup)(void*);
    curl_slist* (*slist_append)(curl_slist*, const char*);
    void (*slist_free_all)(curl_slist*);
    int (*global_init)(long);
    /* For WebSockets, on a connection made in connect-only mode; NULL in a libcurl without them,
     * older than 7.18.2. */
    int (*easy_send)(void*, const void*, size_t, size_t*);
    int (*easy_recv)(void*, void*, size_t, size_t*);
    /* For the transfer thread, which every libcurl since 7.28 has. */
    void* (*multi_init)(void);
    int (*multi_setopt)(void*, int, ...);
    int (*multi_add_handle)(void*, void*);
    int (*multi_remove_handle)(void*, void*);
    int (*multi_perform)(void*, int*);
    int (*multi_wait)(void*, curl_waitfd*, unsigned, int, int*);
    curl_msg* (*multi_info_read)(void*, int*);
    curl_version* (*version_info)(int);
    /* For streams, from libcurl 7.18; NULL before. */
    int (*easy_pause)(void*, int);
} curl;
static void* curl_lib;

#ifdef CX_STATIC_CURL
/* A static program, as for armv7-linux, opens no library: libcurl is linked into it, with OpenSSL,
 * where the build finds them, and its functions are found by name here (CLX-943). */
#define CURL_LINKED(X) \
    X(curl_easy_init) X(curl_easy_setopt) X(curl_easy_perform) X(curl_easy_getinfo) X(curl_easy_cleanup) \
    X(curl_slist_append) X(curl_slist_free_all) X(curl_global_init) X(curl_easy_send) X(curl_easy_recv) \
    X(curl_multi_init) X(curl_multi_setopt) X(curl_multi_add_handle) X(curl_multi_remove_handle) \
    X(curl_multi_perform) X(curl_multi_wait) X(curl_multi_info_read) X(curl_easy_pause) X(curl_version_info) \
    X(SSL_version) X(SSL_get_current_cipher) X(SSL_CIPHER_get_id)
#define X(name) extern void name(void);
CURL_LINKED(X)
#undef X
static void* curl_symbol(void* lib, const char* name) {
    (void)lib;
#define X(f) if (strcmp(name, #f) == 0) return (void*)f;
    CURL_LINKED(X)
#undef X
    return NULL;
}
#else
static void* curl_symbol(void* lib, const char* name) { return dlsym(lib, name); }
#endif
static int curl_loaded;
static int curl_http2; /* whether it's built with HTTP/2, nghttp2 */
static cx_u32 curl_state;
/* struct curl_blob, for CURLOPT_CAINFO_BLOB, with CURL_BLOB_COPY: libcurl keeps its own copy. */
typedef struct {
    void* data;
    size_t len;
    unsigned flags;
} curl_blob;
enum { BLOB_COPY = 1 };
/* Whether it takes CURLOPT_CAINFO_BLOB, as libcurl 7.77 and later do with OpenSSL, LibreSSL,
 * Secure Transport and others, for a request with `trust` (CLX-707). */
static int curl_blobs;

static void curl_load(void) {
#ifdef CX_STATIC_CURL
    void* lib = &curl;
#else
#ifdef __APPLE__
    /* Every macOS has it, in the shared cache, which dlopen finds by this path. */
    const char* names[] = {"/usr/lib/libcurl.4.dylib", "libcurl.4.dylib", "libcurl.dylib"};
#else
    const char* names[] = {"libcurl.so.4", "libcurl-gnutls.so.4", "libcurl.so"};
#endif
    void* lib = NULL;
    for (int i = 0; i < 3 && !lib; i++) lib = dlopen(names[i], RTLD_NOW | RTLD_LOCAL);
    if (!lib) return;
#endif
    curl_lib = lib;
    void** fns[] = {(void**)&curl.easy_init, (void**)&curl.easy_setopt, (void**)&curl.easy_perform, (void**)&curl.easy_getinfo,
                    (void**)&curl.easy_cleanup, (void**)&curl.slist_append, (void**)&curl.slist_free_all, (void**)&curl.global_init};
    const char* syms[] = {"curl_easy_init", "curl_easy_setopt", "curl_easy_perform", "curl_easy_getinfo",
                          "curl_easy_cleanup", "curl_slist_append", "curl_slist_free_all", "curl_global_init"};
    for (int i = 0; i < 8; i++) {
        *fns[i] = curl_symbol(lib, syms[i]);
        if (!*fns[i]) return;
    }
    *(void**)&curl.easy_send = curl_symbol(lib, "curl_easy_send");
    *(void**)&curl.easy_recv = curl_symbol(lib, "curl_easy_recv");
    void** multi[] = {(void**)&curl.multi_init, (void**)&curl.multi_setopt, (void**)&curl.multi_add_handle,
                      (void**)&curl.multi_remove_handle, (void**)&curl.multi_perform, (void**)&curl.multi_wait,
                      (void**)&curl.multi_info_read};
    const char* multi_syms[] = {"curl_multi_init", "curl_multi_setopt", "curl_multi_add_handle", "curl_multi_remove_handle",
                                "curl_multi_perform", "curl_multi_wait", "curl_multi_info_read"};
    int all = 1;
    for (int i = 0; i < 7; i++) {
        *multi[i] = curl_symbol(lib, multi_syms[i]);
        all = all && *multi[i];
    }
    if (!all) curl.multi_init = NULL;
    *(void**)&curl.easy_pause = curl_symbol(lib, "curl_easy_pause");
    *(void**)&curl.version_info = curl_symbol(lib, "curl_version_info");
    if (curl.version_info) {
        curl_version* v = curl.version_info(0);
        curl_http2 = v && (v->features & F_HTTP2) != 0;
    }
    /* Not safe to call while another thread uses libcurl, so it's done here, once, before any
     * request's thread starts. A write to a closed TLS connection would raise SIGPIPE, which a
     * server never wants. A program ignores it from the start (see `cx_start`), so this is for a
     * static library, whose host may not. */
    if (curl.global_init(3) != 0) return;
    struct sigaction sa;
    if (sigaction(SIGPIPE, NULL, &sa) == 0 && sa.sa_handler == SIG_DFL) signal(SIGPIPE, SIG_IGN);
    /* An older libcurl doesn't know the option, and one whose TLS library can't take certificates
     * from memory says it isn't built in, so a request with `trust` there fails with E_UNAVAILABLE
     * rather than being made with the system's roots. */
    void* probe = curl.easy_init();
    if (probe) {
        /* Not empty, as libcurl 8 takes no empty blob. It's only read once a connection's made. */
        curl_blob some = {(void*)"-", 1, BLOB_COPY};
        curl_blobs = curl.easy_setopt(probe, O_CAINFO_BLOB, &some) == 0;
        CX_PROBED(SYSTEM, curl.easy_cleanup(probe));
    }
    curl_loaded = 1;
}

static void ws_base64(const cx_u8* p, size_t n, char* out);

/* The certificates of a request with `trust`, in DER each after its length in 3 bytes, as PEM
 * blocks, which CURLOPT_CAINFO_BLOB takes as a CA file's (CLX-707). */
static int trust_pem(const cx_u8* trust, size_t trust_len, bytes* out) {
    static const char begin[] = "-----BEGIN CERTIFICATE-----\n", end[] = "-----END CERTIFICATE-----\n";
    for (size_t at = 0; at + 3 <= trust_len;) {
        size_t n = (size_t)trust[at] << 16 | (size_t)trust[at + 1] << 8 | trust[at + 2];
        at += 3;
        if (n > trust_len - at) return 0;
        if (!add(out, begin, sizeof begin - 1)) return 0;
        for (size_t i = 0; i < n; i += 48) {
            char line[66];
            ws_base64(trust + at + i, n - i < 48 ? n - i : 48, line);
            size_t k = strlen(line);
            line[k] = '\n';
            if (!add(out, line, k + 1)) return 0;
        }
        if (!add(out, end, sizeof end - 1)) return 0;
        at += n;
    }
    return 1;
}

/* Has the transfer `h` trust these certificates and no others: CURLOPT_CAINFO_BLOB is read in
 * place of the CA file, which is cleared too, and a CA directory, which Debian's and Ubuntu's
 * libcurl read beside it, is cleared. A TLS library that reads no CA directory, such as Secure
 * Transport or Rustls, has libcurl refuse CURLOPT_CAPATH with CURLE_NOT_BUILT_IN, 4, whatever it's
 * given, and has none to clear. 0 if libcurl can't. */
static int trust_only(void* h, const cx_u8* trust, size_t trust_len) {
    bytes pem = {0};
    int set = trust_pem(trust, trust_len, &pem);
    curl_blob blob = {pem.p, pem.len, BLOB_COPY};
    int path = set ? curl.easy_setopt(h, O_CAPATH, (const char*)NULL) : -1;
    set = set && (path == 0 || path == 4) && curl.easy_setopt(h, O_CAINFO, (const char*)NULL) == 0 &&
          curl.easy_setopt(h, O_CAINFO_BLOB, &blob) == 0;
    free(pem.p);
    return set;
}

static int curl_error(int e) {
    switch (e) {
    case 3: return E_BAD_URL;
    /* CURLE_UNSUPPORTED_PROTOCOL: the URLs that get here are http:// or https://, so it's the
     * server's answer that isn't HTTP/1.x ("Received HTTP/0.9 when not allowed"), as an
     * HTTP/2-only server's is, or a redirect to another scheme. WinHTTP calls both
     * ERROR_WINHTTP_INVALID_SERVER_RESPONSE and ERROR_WINHTTP_REDIRECT_FAILED. */
    case 1: return E_PROTOCOL;
    case 6: return E_RESOLVE;
    case 7: return E_CONNECT;
    case 28: return E_TIMEOUT;
    case 35:
    case 53:
    case 54:
    case 58:
    case 59:
    case 60:
    case 64:
    case 66:
    case 77:
    case 80:
    case 82:
    case 83:
    case 90:
    case 91:
    case 98: return E_TLS;
    case 8:
    case 16:
    case 18:
    case 47:
    case 52:
    case 55:
    case 56:
    case 61:
    case 92:
    case 95: return E_PROTOCOL;
    default: return E_OS;
    }
}

/* CURL_WRITEFUNC_PAUSE, and CURLPAUSE_CONT for curl_easy_pause. */
enum { WRITE_PAUSE = 0x10000001, PAUSE_CONT = 0 };

/* The status of the response whose header lines are in `raw`, from its status line. */
static cx_u32 raw_status(const bytes* raw) {
    size_t i = 0;
    while (i < raw->len && raw->p[i] != ' ' && raw->p[i] != '\n') i++;
    cx_u32 s = 0;
    for (i++; i < raw->len && raw->p[i] >= '0' && raw->p[i] <= '9' && s < 1000; i++) s = s * 10 + (cx_u32)(raw->p[i] - '0');
    return s;
}

/* Gives the program the stream's status, header lines and version, from `raw`. */
static void stream_publish(request* r) {
    r->status = raw_status(&r->raw);
    r->used = line_version(r->raw.p, r->raw.len);
    set_reason(r, 1);
    if (!tidy_headers(r, 1)) cx_panic_capacity();
    stream_head(r);
}

/* A stream's headers are the response's once the blank line after them has come, unless it's a
 * 100 Continue, whose response comes after, or a redirect libcurl follows. */
static void stream_headers_end(request* r) {
    cx_u32 status = raw_status(&r->raw);
    if (status < 200) return;
    if (r->follow && (status == 301 || status == 302 || status == 303 || status == 307 || status == 308)) {
        for (size_t i = 0; i < r->raw.len; i++) {
            if ((i == 0 || r->raw.p[i - 1] == '\n') && starts_ci(r->raw.p + i, r->raw.len - i, "location:")) return;
        }
    }
    stream_publish(r);
}

/* Some of a stream's body: kept for the program, or, once it holds STREAM_KEEP bytes the program
 * hasn't taken, the transfer pauses, to go on once the program takes them, and libcurl gives
 * these again then. */
static size_t stream_body(request* r, char* p, size_t k) {
    if (!__atomic_load_n(&r->head_ready, __ATOMIC_ACQUIRE)) stream_publish(r);
    if (__atomic_load_n(&r->cancel, __ATOMIC_ACQUIRE)) return 0;
    stream_lock(r);
    if (r->data.len >= STREAM_KEEP && curl.easy_pause) {
        r->paused = 1;
        stream_unlock(r);
        return WRITE_PAUSE;
    }
    stream_unlock(r);
    stream_add(r, p, k);
    return k;
}

static size_t on_body(char* p, size_t size, size_t n, void* user) {
    request* r = user;
    size_t k = size * n;
    if (r->read_ms) r->last_io = now_ms();
    if (r->stream) return stream_body(r, p, k);
    if (r->to_path) {
        /* libcurl gives no body of a redirect it follows, so this is the response's. */
        r->status = raw_status(&r->raw);
        int e = body_take(r, p, k);
        if (e) r->error = e;
        return e ? 0 : k;
    }
    if (r->data.len + k > r->limit) {
        r->error = E_TOO_LONG;
        return 0;
    }
    if (!add(&r->data, p, k)) return 0;
    note_progress(r);
    return k;
}

/* CURL_READFUNC_ABORT; CURL_SEEKFUNC_OK and _CANTSEEK. */
enum { READ_ABORT = 0x10000000, SEEK_OK = 0, SEEK_CANT = 2 };

/* Some of a body from a file, as libcurl sends it (CLX-546). */
static size_t on_read(char* p, size_t size, size_t n, void* user) {
    request* r = user;
    size_t k = size * n;
    if (k > r->body_len - r->upload_at) k = (size_t)(r->body_len - r->upload_at);
    if (!k) return 0;
    int e = source_read(r, r->upload_at, p, k);
    if (e) {
        r->error = e;
        return READ_ABORT;
    }
    r->upload_at += k;
    return k;
}

/* Where libcurl reads the file next: from the start, to send it again after a redirect that keeps
 * the body (307 or 308). */
static int on_seek(void* user, long long offset, int origin) {
    request* r = user;
    if (origin != SEEK_SET || offset < 0 || (cx_u64)offset > r->body_len) return SEEK_CANT;
    r->upload_at = (cx_u64)offset;
    return SEEK_OK;
}

static size_t on_header(char* p, size_t size, size_t n, void* user) {
    request* r = user;
    size_t k = size * n;
    r->connected = 1;
    if (r->read_ms) r->last_io = now_ms();
    /* A stream's trailers, after its body, aren't kept: its headers are the program's by then. */
    if (r->stream && __atomic_load_n(&r->head_ready, __ATOMIC_ACQUIRE)) return k;
    if (r->stream && ((k == 2 && p[0] == '\r' && p[1] == '\n') || (k == 1 && p[0] == '\n'))) {
        stream_headers_end(r);
        return k;
    }
    /* Each response's status line starts its headers: a redirect's, or a 100 Continue's, are
     * dropped for the next. */
    if (k >= 5 && memcmp(p, "HTTP/", 5) == 0) {
        r->raw.len = 0;
        /* A server that took HTTP/1.1 in the TLS handshake, when the request wants HTTP/2 or
         * nothing: libcurl has no way to offer HTTP/2 alone, as WinHTTP has. */
        if (r->version == V_HTTP2_ONLY && line_version(p, k) != 20) {
            r->error = E_PROTOCOL;
            return 0;
        }
        if (!add(&r->raw, p, k)) return 0;
        /* A 303 after a method libcurl only knows by name is followed with a GET, which a libcurl
         * older than 8.13 can't be told to do: it would send the method again, with no body.
         * Without the name, it sends what it makes of a POST after a 303, a GET. */
        if (r->easy && r->custom && r->follow && raw_status(&r->raw) == 303) {
            curl.easy_setopt(r->easy, O_CUSTOMREQUEST, (const char*)NULL);
        }
        return k;
    }
    return add(&r->raw, p, k) ? k : 0;
}

/* One of libcurl's times, in nanoseconds: in microseconds from 7.61, or else in seconds. */
static cx_u64 curl_time(void* h, int us_info, int s_info) {
    long long us = 0;
    if (curl.easy_getinfo(h, us_info, &us) == 0) return us > 0 ? (cx_u64)us * 1000 : 0;
    double s = 0;
    if (curl.easy_getinfo(h, s_info, &s) == 0 && s > 0) return (cx_u64)(s * 1e9);
    return 0;
}

/* struct curl_sockaddr: the address libcurl is about to open a socket for, with room after
 * `addr` for a sockaddr_in6. */
typedef struct {
    int family, socktype, protocol;
    unsigned int addrlen;
    struct sockaddr addr;
} curl_sockaddr;

/* CURLOPT_OPENSOCKETFUNCTION for a request with `public_only` (CLX-694): called for each address
 * of each connection it makes, redirects' too, before anything is sent. One that isn't public
 * gets no socket, CURL_SOCKET_BAD, which fails that connection. */
static int on_open_socket(void* data, int purpose, curl_sockaddr* a) {
    request* r = data;
    (void)purpose;
    int ok = 0;
    if (a->family == AF_INET && a->addrlen >= sizeof(struct sockaddr_in)) {
        const struct sockaddr_in* in = (const struct sockaddr_in*)(void*)&a->addr;
        ok = (int)cx_http_public(4, (const cx_u8*)&in->sin_addr);
    } else if (a->family == AF_INET6 && a->addrlen >= sizeof(struct sockaddr_in6)) {
        const struct sockaddr_in6* in = (const struct sockaddr_in6*)(void*)&a->addr;
        ok = (int)cx_http_public(6, (const cx_u8*)&in->sin6_addr);
    }
    if (!ok) {
        r->refused = 1;
        return -1;
    }
#ifdef SOCK_CLOEXEC
    int fd = socket(a->family, a->socktype | SOCK_CLOEXEC, a->protocol);
#else
    int fd = socket(a->family, a->socktype, a->protocol);
    if (fd >= 0) fcntl(fd, F_SETFD, FD_CLOEXEC);
#endif
    return fd;
}

/* A libcurl handle set up for the request, with its header lines in `r->list`, or NULL. */
static void* curl_begin(request* r) {
    void* h = curl.easy_init();
    if (!h) return NULL;
    curl_slist* list = NULL;
    for (char* line = r->head; *line;) {
        char* next = strstr(line, "\r\n");
        if (!next) break;
        *next = 0;
        list = curl.slist_append(list, line);
        *next = '\r';
        line = next + 2;
    }
    /* What libcurl adds on its own, which WinHTTP doesn't, taken off unless the caller gave it. */
    if (!has_header(r->head, "accept")) list = curl.slist_append(list, "Accept:");
    if (!has_header(r->head, "expect")) list = curl.slist_append(list, "Expect:");
    if (r->with_body && !has_header(r->head, "content-type")) list = curl.slist_append(list, "Content-Type:");
    curl.easy_setopt(h, O_NOSIGNAL, 1L);
    curl.easy_setopt(h, O_URL, r->url);
    curl.easy_setopt(h, O_PROXY, "");
    curl.easy_setopt(h, O_USERAGENT, "Calx");
    /* HTTP/2 needs a libcurl built with nghttp2. Without it, a request that may have HTTP/1.1
     * has it, and one that wants HTTP/2 alone never gets here. */
    long version = r->version == V_HTTP1 || !curl_http2 ? CV_1_1 : r->version == V_HTTP2 ? CV_2TLS : CV_2_PRIOR;
    curl.easy_setopt(h, O_HTTP_VERSION, version);
    /* An HTTP/2 request to a host that a request before it is connecting to waits to go over
     * that connection, rather than open another. */
    if (version != CV_1_1 && !r->public_only) curl.easy_setopt(h, O_PIPEWAIT, 1L);
    if (r->public_only) {
        /* Each connection's address is checked as its socket is opened. It neither takes a kept
         * connection nor leaves one, and its transfer thread has only such requests, so even a
         * redirect, which libcurl lets reuse one, finds none another request made. */
        curl.easy_setopt(h, O_OPENSOCKETFUNCTION, on_open_socket);
        curl.easy_setopt(h, O_OPENSOCKETDATA, r);
        curl.easy_setopt(h, O_FRESH_CONNECT, 1L);
        curl.easy_setopt(h, O_FORBID_REUSE, 1L);
    }
    if (r->trust) {
        /* libcurl keeps a connection, and a TLS session, for a request whose CA blob and paths are
         * the same, so none is shared with a request that trusts others, redirects' connections
         * included (CLX-707). */
        if (!trust_only(h, r->trust, r->trust_len)) {
            r->error = E_UNAVAILABLE;
            CX_PROBED(SYSTEM, curl.easy_cleanup(h));
            curl.slist_free_all(list);
            return NULL;
        }
    }
    curl.easy_setopt(h, O_PROTOCOLS, 3L);
    curl.easy_setopt(h, O_REDIR_PROTOCOLS, r->https ? 2L : 3L);
    /* With none to follow, a redirect is the response (CLX-512); one past the most fails with
     * CURLE_TOO_MANY_REDIRECTS. */
    curl.easy_setopt(h, O_FOLLOWLOCATION, r->follow ? 1L : 0L);
    curl.easy_setopt(h, O_MAXREDIRS, (long)r->follow);
    /* A stream's timeout is for its headers, which its transfer thread keeps to, since libcurl's
     * is for the whole transfer. libcurl's connect timeout is for TCP and TLS both; the read limit
     * is the transfer thread's to keep (CLX-502). */
    cx_u32 connect = r->connect_ms && r->connect_ms < r->timeout_ms ? r->connect_ms : r->timeout_ms;
    if (r->stream || r->connect_ms) curl.easy_setopt(h, O_CONNECTTIMEOUT_MS, (long)connect);
    if (!r->stream) curl.easy_setopt(h, O_TIMEOUT_MS, (long)r->timeout_ms);
    curl.easy_setopt(h, O_HTTPHEADER, list);
    curl.easy_setopt(h, O_WRITEFUNCTION, on_body);
    curl.easy_setopt(h, O_WRITEDATA, r);
    curl.easy_setopt(h, O_HEADERFUNCTION, on_header);
    curl.easy_setopt(h, O_HEADERDATA, r);
    if (r->is_head) {
        curl.easy_setopt(h, O_NOBODY, 1L);
    } else if (r->with_body) {
        curl.easy_setopt(h, O_POST, 1L);
        curl.easy_setopt(h, O_POSTFIELDSIZE_LARGE, (long long)r->body_len);
        if (r->from_path) {
            /* Read from the file as it's sent, with its length as the Content-Length (CLX-546). */
            curl.easy_setopt(h, O_READFUNCTION, on_read);
            curl.easy_setopt(h, O_READDATA, r);
            curl.easy_setopt(h, O_SEEKFUNCTION, on_seek);
            curl.easy_setopt(h, O_SEEKDATA, r);
        } else {
            curl.easy_setopt(h, O_POSTFIELDS, r->body ? (const char*)r->body : "");
        }
    } else {
        curl.easy_setopt(h, O_HTTPGET, 1L);
    }
    if (r->custom) {
        /* Sent as a POST, under its own name. After a 301 or 302 it goes again with its body, as
         * the Fetch standard has it and WinHTTP and URLSession send it. A 303 makes it a GET,
         * which libcurl 8.13 and later do with CURLFOLLOW_OBEYCODE, and on_header does for the
         * others. */
        curl.easy_setopt(h, O_CUSTOMREQUEST, r->method);
        curl.easy_setopt(h, O_POSTREDIR, (long)REDIR_POST_301_302);
        if (r->follow) curl.easy_setopt(h, O_FOLLOWLOCATION, (long)FOLLOW_OBEYCODE);
    }
    curl.easy_setopt(h, O_PRIVATE, r);
    r->list = list;
    return h;
}

/* Whether the request's connection is made, TLS and all: libcurl has got as far as sending it. */
static int curl_connected(request* r, void* h) {
    if (!r->connected && h && curl_time(h, I_PRETRANSFER_T, I_PRETRANSFER) > 0) r->connected = 1;
    return r->connected;
}

/* Takes what the finished transfer gave, `e` its CURLcode, and lets the handle go. */
static void curl_end(request* r, void* h, int e) {
    if (r->error) {
        /* on_body's or on_header's, which ended the transfer */
    } else if (e != 0) {
        r->error = curl_error(e), r->code = e;
        if (r->refused && r->error != E_TLS && r->error != E_PROTOCOL && r->error != E_TOO_LONG) {
            /* An address that isn't public was refused (CLX-694): libcurl says it couldn't
             * connect, or ran out of time trying the host's others. A failure past the connection,
             * on another of its addresses that's public, is that failure. */
            r->error = E_CONNECT;
        } else if (r->error == E_TIMEOUT) {
            curl_connected(r, h);
            r->error = timed_out(r);
        }
    } else if (r->stream) {
        /* A response with no body gives its headers here, and one with a body gave them already. */
        if (!__atomic_load_n(&r->head_ready, __ATOMIC_ACQUIRE)) stream_publish(r);
    } else {
        long status = 0;
        curl.easy_getinfo(h, I_RESPONSE_CODE, &status);
        r->status = (cx_u32)status;
        r->used = line_version(r->raw.p, r->raw.len);
        long connects = 1;
        curl.easy_getinfo(h, I_NUM_CONNECTS, &connects);
        r->reused = connects == 0;
        if (!r->reused) {
            r->times[T_RESOLVE] = curl_time(h, I_NAMELOOKUP_T, I_NAMELOOKUP);
            r->times[T_CONNECT] = curl_time(h, I_CONNECT_T, I_CONNECT);
            if (r->https) r->times[T_TLS] = curl_time(h, I_APPCONNECT_T, I_APPCONNECT);
        }
        r->times[T_FIRST_BYTE] = curl_time(h, I_STARTTRANSFER_T, I_STARTTRANSFER);
        r->times[T_TOTAL] = curl_time(h, I_TOTAL_T, I_TOTAL);
        set_reason(r, 1);
        if (!tidy_headers(r, 1)) cx_panic_capacity();
        /* A body that's empty gave on_body nothing, so its Content-Length is taken here, as
         * WinHTTP's is: 0 is a total, not one that isn't known. */
        if (!r->sized) note_progress(r);
    }
    CX_PROBED(SYSTEM, curl.easy_cleanup(h));
    curl.slist_free_all(r->list);
    r->list = NULL;
}

/* A request on a thread of its own, with a libcurl too old for the transfer thread. */
static void run(request* r) {
    void* h = curl_begin(r);
    if (!h) {
        if (!r->error) r->error = E_OS, r->code = ENOMEM;
        return;
    }
    r->easy = h;
    int e = CX_PROBED(WAITS, curl.easy_perform(h));
    r->easy = NULL;
    curl_end(r, h, e);
}

/* --- Linux and macOS: the transfer threads ------------------------------------------------- *
 *
 * Requests run together on a thread, on a libcurl multi handle, so a connection a request opens is
 * kept for the next one to the same host, as WinHTTP's session keeps it, and HTTP/2 requests to a
 * host go over one connection at once (CLX-383). There are three, each with its own connections:
 * one for HTTP/1.1 requests (and `Http2` ones over http://, which ALPN can't offer h2 on), one for
 * `Http2` over TLS, and one for `Http2Only`, so that an HTTP/2 request never goes over a kept
 * HTTP/1.1 connection: to a server that would have taken HTTP/2, or, with libcurl 8.5, as h2c's
 * prior knowledge sent down a connection that spoke HTTP/1.1. Requests with `public_only` have
 * three more of their own (CLX-694), which share no connection, so none of theirs can be one that
 * another request made to an address that isn't public. A thread does every libcurl
 * call on its requests' handles. `cx_http_start` puts a request in its queue, and a byte down a
 * pipe wakes it; it says a request has finished by `done_cond`. */

typedef struct pool {
    void* multi;
    int running;
    cx_u32 state;
    int wake[2];
    request* head;
    request** tail;
    pthread_mutex_t lock;
    /* Under `lock`: streams the program closed, or took some of the body of while their transfer
     * was paused, for the thread to look at again. */
    request* poked;
    /* The thread's own: streams whose headers haven't come, which it holds to their timeout. */
    request* waiting;
    /* And requests with a read limit, which it holds to that (CLX-502). */
    request* reading;
} pool;

static pool pools[6] = {{NULL, 0, 0, {-1, -1}, NULL, &pools[0].head, PTHREAD_MUTEX_INITIALIZER, NULL, NULL, NULL},
                        {NULL, 0, 0, {-1, -1}, NULL, &pools[1].head, PTHREAD_MUTEX_INITIALIZER, NULL, NULL, NULL},
                        {NULL, 0, 0, {-1, -1}, NULL, &pools[2].head, PTHREAD_MUTEX_INITIALIZER, NULL, NULL, NULL},
                        {NULL, 0, 0, {-1, -1}, NULL, &pools[3].head, PTHREAD_MUTEX_INITIALIZER, NULL, NULL, NULL},
                        {NULL, 0, 0, {-1, -1}, NULL, &pools[4].head, PTHREAD_MUTEX_INITIALIZER, NULL, NULL, NULL},
                        {NULL, 0, 0, {-1, -1}, NULL, &pools[5].head, PTHREAD_MUTEX_INITIALIZER, NULL, NULL, NULL}};
static pthread_mutex_t done_lock = PTHREAD_MUTEX_INITIALIZER;
static pthread_cond_t done_cond = PTHREAD_COND_INITIALIZER;

static void transfer_done(request* r) {
    file_end(r);
    pthread_mutex_lock(&done_lock);
    __atomic_store_n(&r->state, 1, __ATOMIC_SEQ_CST);
    if (r->stream) stream_tell(r);
    else request_tell(r);
    pthread_cond_broadcast(&done_cond);
    pthread_mutex_unlock(&done_lock);
}

static void pool_wake(pool* p) {
    char b = 1;
    if (write(p->wake[1], &b, 1) < 0) {
        /* The pipe is full, so the thread will wake anyway. */
    }
}

/* Has the stream's transfer thread look at it again, from the program's thread. */
static void stream_poke(request* r) {
    pool* p = r->pool;
    pthread_mutex_lock(&p->lock);
    if (!__atomic_load_n(&r->poke, __ATOMIC_ACQUIRE)) {
        __atomic_store_n(&r->poke, 1, __ATOMIC_RELEASE);
        r->poked = p->poked;
        p->poked = r;
    }
    pthread_mutex_unlock(&p->lock);
    pool_wake(p);
}

/* Takes the stream off the list of those whose headers haven't come, if it's there. */
static void unwait(pool* p, request* r) {
    for (request** at = &p->waiting; *at; at = &(*at)->waiting) {
        if (*at == r) {
            *at = r->waiting;
            r->waiting = NULL;
            return;
        }
    }
}

/* Takes the request off the list of those with a read limit, if it's there. */
static void unread(pool* p, request* r) {
    for (request** at = &p->reading; *at; at = &(*at)->reads) {
        if (*at == r) {
            *at = r->reads;
            r->reads = NULL;
            return;
        }
    }
}

/* Ends a running transfer before libcurl has, with `error`. */
static void transfer_end(pool* p, request* r, int error) {
    unwait(p, r);
    unread(p, r);
    curl.multi_remove_handle(p->multi, r->easy);
    if (!r->error) r->error = error;
    curl_end(r, r->easy, 0);
    r->easy = NULL;
    transfer_done(r);
}

/* What a stream on the list was poked for: the program closed it, or it's paused and the program
 * has taken what it held. A stream that's finished, or not begun, needs nothing; one not begun is
 * ended as it's taken from the queue. */
static void poked(pool* p, request* r) {
    if (r->easy && !__atomic_load_n(&r->state, __ATOMIC_ACQUIRE)) {
        if (__atomic_load_n(&r->cancel, __ATOMIC_ACQUIRE)) {
            transfer_end(p, r, E_OS);
        } else {
            stream_lock(r);
            int go = r->paused && r->data.len < STREAM_KEEP;
            if (go) r->paused = 0;
            stream_unlock(r);
            /* This may give the body it paused on to on_body at once. */
            if (go) curl.easy_pause(r->easy, PAUSE_CONT);
        }
    }
    /* Off the list now, so the program, waiting in cx_http_stream_close, may free it. */
    pthread_mutex_lock(&done_lock);
    __atomic_store_n(&r->poke, 0, __ATOMIC_RELEASE);
    pthread_cond_broadcast(&done_cond);
    pthread_mutex_unlock(&done_lock);
}

static void* transfers(void* arg) {
    pool* p = arg;
    for (;;) {
        pthread_mutex_lock(&p->lock);
        request* r = p->head;
        p->head = NULL, p->tail = &p->head;
        pthread_mutex_unlock(&p->lock);
        while (r) {
            request* next = r->queued;
            if (r->stream && __atomic_load_n(&r->cancel, __ATOMIC_ACQUIRE)) {
                /* closed before it began */
                transfer_done(r);
                r = next;
                continue;
            }
            r->easy = curl_begin(r);
            int e = r->easy ? curl.multi_add_handle(p->multi, r->easy) : 0;
            if (!r->easy || e != 0) {
                /* unless curl_begin said what went wrong */
                if (!r->error) r->error = E_OS, r->code = r->easy ? e : ENOMEM;
                if (r->easy) CX_PROBED(SYSTEM, curl.easy_cleanup(r->easy));
                r->easy = NULL;
                curl.slist_free_all(r->list);
                r->list = NULL;
                transfer_done(r);
            } else if (r->stream) {
                r->head_deadline = now_ms() + r->timeout_ms;
                r->waiting = p->waiting;
                p->waiting = r;
            } else if (r->read_ms) {
                r->reads = p->reading;
                p->reading = r;
            }
            r = next;
        }
        pthread_mutex_lock(&p->lock);
        r = p->poked;
        p->poked = NULL;
        pthread_mutex_unlock(&p->lock);
        while (r) {
            request* next = r->poked;
            poked(p, r);
            r = next;
        }
        int running = 0, left = 0;
        (void)CX_PROBED(SYSTEM, curl.multi_perform(p->multi, &running));
        curl_msg* m;
        while ((m = curl.multi_info_read(p->multi, &left))) {
            if (m->msg != 1) continue;
            void* h = m->easy;
            int e = m->data.result;
            request* q = NULL;
            curl.easy_getinfo(h, I_PRIVATE, &q);
            curl.multi_remove_handle(p->multi, h);
            if (q) {
                unwait(p, q);
                unread(p, q);
                curl_end(q, h, e);
                q->easy = NULL;
                transfer_done(q);
            }
        }
        /* Streams whose headers came are off the list, and those whose time for them is up
         * end. The wait is until the next is due, at most a second. */
        cx_u64 now = now_ms();
        int wait_ms = 1000;
        for (request** at = &p->waiting; *at;) {
            request* s = *at;
            if (__atomic_load_n(&s->head_ready, __ATOMIC_ACQUIRE)) {
                *at = s->waiting;
                s->waiting = NULL;
            } else if (now >= s->head_deadline) {
                curl_connected(s, s->easy);
                transfer_end(p, s, timed_out(s));
            } else {
                if (s->head_deadline - now < (cx_u64)wait_ms) wait_ms = (int)(s->head_deadline - now);
                at = &s->waiting;
            }
        }
        /* Requests with a read limit end once nothing has come for that long since they
         * connected, unless more of their body went. The connection's made, or a read done, when
         * the socket stirs, which wakes the wait. */
        for (request** at = &p->reading; *at;) {
            request* s = *at;
            if (!curl_connected(s, s->easy)) {
                at = &s->reads;
                continue;
            }
            if (!s->last_io) s->last_io = now;
            cx_u64 due = s->last_io + s->read_ms;
            if (now >= due) {
                long long sent = 0;
                curl.easy_getinfo(s->easy, I_SIZE_UPLOAD_T, &sent);
                if (sent == s->sent_seen) {
                    transfer_end(p, s, E_TIMEOUT);
                    continue;
                }
                s->sent_seen = sent;
                s->last_io = now;
                due = now + s->read_ms;
            }
            if (due - now < (cx_u64)wait_ms) wait_ms = (int)(due - now);
            at = &s->reads;
        }
        curl_waitfd wake = {p->wake[0], POLLIN, 0};
        (void)CX_PROBED(WAITS, curl.multi_wait(p->multi, &wake, 1, wait_ms, NULL));
        char drain[64];
        while (read(p->wake[0], drain, sizeof drain) > 0) {
        }
    }
    return NULL;
}

static void pool_open(pool* p) {
    if (!curl.multi_init || !(p->multi = curl.multi_init())) return;
    /* Already so from libcurl 7.62, but not before. A `public_only` pool's requests share no
     * connection, HTTP/2's either. */
    curl.multi_setopt(p->multi, M_PIPELINING, p >= &pools[3] ? 0L : (long)PIPE_MULTIPLEX);
    if (pipe(p->wake) != 0) return;
    for (int i = 0; i < 2; i++) {
        fcntl(p->wake[i], F_SETFD, FD_CLOEXEC);
        fcntl(p->wake[i], F_SETFL, fcntl(p->wake[i], F_GETFL) | O_NONBLOCK);
    }
#ifdef CX_STATICLIB
    /* The thread never ends, so a host that closes the library mustn't take its code: this keeps it
     * loaded, and a library opened again is the same one. */
    Dl_info in;
    if (dladdr((void*)(uintptr_t)transfers, &in) && in.dli_fname) (void)dlopen(in.dli_fname, RTLD_NOW | RTLD_NOLOAD | RTLD_NODELETE);
#endif
    pthread_t t;
    if (cx_os_thread(&t, transfers, p) != 0) return;
    pthread_detach(t);
    p->running = 1;
}

static void pool_open_1(void) { pool_open(&pools[0]); }
static void pool_open_2(void) { pool_open(&pools[1]); }
static void pool_open_3(void) { pool_open(&pools[2]); }
static void pool_open_4(void) { pool_open(&pools[3]); }
static void pool_open_5(void) { pool_open(&pools[4]); }
static void pool_open_6(void) { pool_open(&pools[5]); }

/* Gives the request to its transfer thread, if there's one. */
static int transfer(request* r) {
    static void (*const opens[6])(void) = {pool_open_1, pool_open_2, pool_open_3, pool_open_4, pool_open_5, pool_open_6};
    int which = (r->version == V_HTTP2_ONLY ? 2 : r->version == V_HTTP2 && r->https ? 1 : 0) + (r->public_only ? 3 : 0);
    pool* p = &pools[which];
    once(&p->state, opens[which]);
    if (!p->running) return 0;
    r->started = 2;
    r->pool = p;
    pthread_mutex_lock(&p->lock);
    r->queued = NULL;
    *p->tail = r;
    p->tail = &r->queued;
    pthread_mutex_unlock(&p->lock);
    pool_wake(p);
    return 1;
}


#endif

/* --- Requests over a local socket (CLX-480) ------------------------------------------------ *
 *
 * A request to local://NAME/ goes over std.net's local socket NAME: a named pipe on Windows, a
 * Unix socket elsewhere, which neither WinHTTP nor every libcurl can use, so it's HTTP/1.1 written
 * here, on a thread of its own, one connection a request, which ends with it ("Connection:
 * close"). Its body comes by Content-Length, chunked, or until the connection ends, and a stream's
 * as it comes, as a remote request's does. */

#ifndef CX_IOS

typedef struct {
#ifdef _WIN32
    HANDLE h, ev;
    int sock; /* `h` is an AF_UNIX socket, at a path, rather than a named pipe (CLX-382) */
    const cx_u32* cancel; /* the request's, which a wait looks at, as a close may come between two */
#else
    int fd;
#endif
} lconn;

#ifdef MSG_NOSIGNAL
#define L_NOSIGNAL MSG_NOSIGNAL
#else
#define L_NOSIGNAL 0 /* macOS: SO_NOSIGPIPE, on the socket */
#endif

/* Where `t` starts in the `n` bytes at `p`, or NULL. */
static char* find_in(char* p, size_t n, const char* t) {
    size_t k = strlen(t);
    for (size_t i = 0; i + k <= n; i++) {
        if (memcmp(p + i, t, k) == 0) return p + i;
    }
    return NULL;
}

#ifdef _WIN32
static cx_u32 l_wsa_state;
static int l_wsa_ok;
static void l_wsa_start(void) {
    WSADATA d;
    l_wsa_ok = WSAStartup(MAKEWORD(2, 2), &d) == 0;
}

/* A Unix socket at a path, as Windows 10 1803 and later have them, connected: 0, or the error. */
static int l_open_unix(request* r, lconn* c) {
    once(&l_wsa_state, l_wsa_start);
    if (!l_wsa_ok) return E_OS;
    struct sockaddr_un a;
    memset(&a, 0, sizeof a);
    a.sun_family = AF_UNIX;
    if (strlen(r->host) >= sizeof a.sun_path) return E_BAD_URL;
    memcpy(a.sun_path, r->host, strlen(r->host) + 1);
    SOCKET s = WSASocketW(AF_UNIX, SOCK_STREAM, 0, NULL, 0, WSA_FLAG_OVERLAPPED);
    if (s == INVALID_SOCKET) {
        r->code = WSAGetLastError();
        return E_OS;
    }
    if (connect(s, (struct sockaddr*)&a, (int)sizeof a) != 0) {
        r->code = WSAGetLastError();
        closesocket(s);
        return E_CONNECT;
    }
    c->ev = CreateEventW(NULL, TRUE, FALSE, NULL);
    if (!c->ev) {
        closesocket(s);
        return E_OS;
    }
    c->sock = 1;
    c->h = (HANDLE)s;
    return 0;
}
#endif

/* Opens the connection: 0, or the error. */
static int l_open(request* r, lconn* c, cx_u64 deadline) {
#ifdef _WIN32
    c->h = INVALID_HANDLE_VALUE;
    if (strpbrk(r->host, "/\\:")) return l_open_unix(r, c);
    /* By the device's root, as std.net opens it: in a confined program \\.\pipe\ is its container's
     * own pipes (CLX-484). WaitNamedPipe takes only \\.\pipe\NAME, and there doesn't wait. */
    static const wchar_t global[] = L"\\\\?\\GLOBALROOT\\Device\\NamedPipe\\";
    size_t g = sizeof global / sizeof global[0] - 1;
    int k = MultiByteToWideChar(CP_UTF8, 0, r->host, -1, NULL, 0);
    wchar_t* path = malloc((size_t)k * sizeof(wchar_t) + (g + 1) * sizeof(wchar_t));
    wchar_t* dot = malloc((size_t)(k + 10) * sizeof(wchar_t));
    if (!path || !dot) cx_panic_capacity();
    wcscpy(path, global);
    MultiByteToWideChar(CP_UTF8, 0, r->host, -1, path + g, k);
    wcscpy(dot, L"\\\\.\\pipe\\");
    MultiByteToWideChar(CP_UTF8, 0, r->host, -1, dot + 9, k);
    DWORD access = FILE_READ_DATA | FILE_WRITE_DATA | FILE_READ_ATTRIBUTES | FILE_WRITE_ATTRIBUTES | SYNCHRONIZE;
    c->h = INVALID_HANDLE_VALUE;
    DWORD e = 0;
    while (now_ms() < deadline) {
        c->h = CreateFileW(path, access, 0, NULL, OPEN_EXISTING, FILE_FLAG_OVERLAPPED | SECURITY_SQOS_PRESENT | SECURITY_IDENTIFICATION, NULL);
        if (c->h != INVALID_HANDLE_VALUE) break;
        e = GetLastError();
        if (e != ERROR_PIPE_BUSY) break;
        if (!WaitNamedPipeW(dot, 100)) Sleep(20);
    }
    free(dot);
    free(path);
    if (c->h == INVALID_HANDLE_VALUE) {
        r->code = (cx_i32)e;
        return e == ERROR_FILE_NOT_FOUND || e == ERROR_PIPE_BUSY ? E_CONNECT : e ? E_OS : E_TIMEOUT;
    }
    c->ev = CreateEventW(NULL, TRUE, FALSE, NULL);
    if (!c->ev) {
        CloseHandle(c->h);
        c->h = INVALID_HANDLE_VALUE;
        return E_OS;
    }
    return 0;
#else
    struct sockaddr_un a;
    memset(&a, 0, sizeof a);
    a.sun_family = AF_UNIX;
    char p[sizeof a.sun_path + 64];
    if (strchr(r->host, '/')) {
        snprintf(p, sizeof p, "%s", r->host);
    } else {
        int n = snprintf(p, sizeof p, "/tmp/calx-local-%u", (unsigned)getuid());
        r->code = cx_own_folder(p);
        if (r->code) return E_CONNECT;
        snprintf(p + n, sizeof p - (size_t)n, "/%s", r->host);
    }
    if (strlen(p) >= sizeof a.sun_path) return E_BAD_URL;
    memcpy(a.sun_path, p, strlen(p) + 1);
    c->fd = socket(AF_UNIX, SOCK_STREAM, 0);
    if (c->fd < 0) {
        r->code = errno;
        return E_OS;
    }
    fcntl(c->fd, F_SETFD, FD_CLOEXEC);
#ifdef __APPLE__
    int yes = 1;
    setsockopt(c->fd, SOL_SOCKET, SO_NOSIGPIPE, &yes, sizeof yes);
#endif
    if (connect(c->fd, (struct sockaddr*)&a, (socklen_t)(offsetof(struct sockaddr_un, sun_path) + strlen(p) + 1)) != 0) {
        r->code = errno;
        close(c->fd);
        c->fd = -1;
        return E_CONNECT;
    }
    return 0;
#endif
}

static void l_close(lconn* c) {
#ifdef _WIN32
    if (c->h != INVALID_HANDLE_VALUE) {
        if (c->sock) closesocket((SOCKET)c->h);
        else CloseHandle(c->h);
    }
    if (c->ev) CloseHandle(c->ev);
    c->h = INVALID_HANDLE_VALUE;
    c->ev = NULL;
#else
    if (c->fd >= 0) close(c->fd);
    c->fd = -1;
#endif
}

/* Reads or writes some of `n` bytes, waiting until `deadline` at most: how many, 0 at the end of
 * what comes, -1 when the time's up, or -2 if it failed or was closed from the program's thread. */
static long l_io(lconn* c, void* p, size_t n, int write, cx_u64 deadline) {
    if (n > 65536) n = 65536;
#ifdef _WIN32
    OVERLAPPED ov;
    memset(&ov, 0, sizeof ov);
    ov.hEvent = c->ev;
    ResetEvent(c->ev);
    DWORD got = 0;
    BOOL ok;
    DWORD e;
    if (c->sock) {
        WSABUF b = {(ULONG)n, (char*)p};
        DWORD flags = 0;
        ok = (write ? WSASend((SOCKET)c->h, &b, 1, NULL, 0, &ov, NULL) : WSARecv((SOCKET)c->h, &b, 1, NULL, &flags, &ov, NULL)) == 0;
        e = ok ? 0 : (DWORD)WSAGetLastError();
        /* A socket that has gone ends a read, as the end does, and fails a write. */
        if (!ok && e != WSA_IO_PENDING) return write ? -2 : 0;
    } else {
        ok = write ? WriteFile(c->h, p, (DWORD)n, NULL, &ov) : ReadFile(c->h, p, (DWORD)n, NULL, &ov);
        e = ok ? 0 : GetLastError();
        if (!ok && e != ERROR_IO_PENDING) return e == ERROR_BROKEN_PIPE || e == ERROR_PIPE_NOT_CONNECTED ? 0 : -2;
    }
    /* In slices, so a close from the program's thread that came before this began is seen. */
    for (;;) {
        cx_u64 now = now_ms();
        DWORD ms = deadline == FOREVER ? 200 : now >= deadline ? 0 : deadline - now > 200 ? 200 : (DWORD)(deadline - now);
        if (WaitForSingleObject(c->ev, ms) == WAIT_OBJECT_0) break;
        int closed = c->cancel && __atomic_load_n(c->cancel, __ATOMIC_ACQUIRE);
        if (closed || (deadline != FOREVER && now_ms() >= deadline)) {
            CancelIoEx(c->h, &ov);
            GetOverlappedResult(c->h, &ov, &got, TRUE);
            return closed ? -2 : -1;
        }
    }
    if (c->sock) {
        DWORD flags = 0;
        if (!WSAGetOverlappedResult((SOCKET)c->h, &ov, &got, FALSE, &flags)) return write ? -2 : 0;
        return (long)got;
    }
    if (!GetOverlappedResult(c->h, &ov, &got, FALSE)) {
        e = GetLastError();
        return e == ERROR_BROKEN_PIPE || e == ERROR_PIPE_NOT_CONNECTED ? 0 : -2;
    }
    return (long)got;
#else
    for (;;) {
        struct pollfd pf = {c->fd, (short)(write ? POLLOUT : POLLIN), 0};
        int ms = deadline == FOREVER ? -1 : now_ms() >= deadline ? 0 : (int)(deadline - now_ms() > 0x7FFFFFFF ? 0x7FFFFFFF : deadline - now_ms());
        int k = poll(&pf, 1, ms);
        if (k < 0 && errno == EINTR) continue;
        if (k == 0) return -1;
        if (k < 0) return -2;
        ssize_t got = write ? send(c->fd, p, n, L_NOSIGNAL) : recv(c->fd, p, n, 0);
        if (got < 0 && (errno == EINTR || errno == EAGAIN)) continue;
        if (got < 0) return write ? -2 : 0;
        return (long)got;
    }
#endif
}

/* Writes all `n` bytes: 0, or the error. */
static int l_write_all(lconn* c, const char* p, size_t n, cx_u64 deadline) {
    while (n) {
        long k = l_io(c, (void*)p, n, 1, deadline);
        if (k == -1) return E_TIMEOUT;
        if (k <= 0) return E_PROTOCOL;
        p += k, n -= (size_t)k;
    }
    return 0;
}

/* What's been read and not yet taken, from `at`. */
typedef struct {
    char buf[65536];
    size_t at, len;
} lread;

/* Reads more into `b`: 1, 0 at the end, or -1 or -2 as l_io gives them. */
static int l_more(lconn* c, lread* b, cx_u64 deadline) {
    if (b->at == b->len) b->at = b->len = 0;
    if (b->len == sizeof b->buf) {
        memmove(b->buf, b->buf + b->at, b->len - b->at);
        b->len -= b->at;
        b->at = 0;
    }
    long k = l_io(c, b->buf + b->len, sizeof b->buf - b->len, 0, deadline);
    if (k > 0) b->len += (size_t)k;
    return k > 0 ? 1 : (int)k;
}

/* Some of the body: kept whole, or for a stream given as it comes. 0, or the error. */
static int l_body(request* r, const char* p, size_t n) {
    if (!n) return 0;
    if (r->stream) {
        stream_lock(r);
        while (r->data.len >= STREAM_KEEP && !__atomic_load_n(&r->cancel, __ATOMIC_ACQUIRE)) stream_sleep(r, FOREVER);
        stream_unlock(r);
        if (__atomic_load_n(&r->cancel, __ATOMIC_ACQUIRE)) return E_OS;
        stream_add(r, p, n);
        return 0;
    }
    if (r->to_path) return body_take(r, p, n);
    if (r->data.len + n > r->limit) return E_TOO_LONG;
    if (!add(&r->data, p, n)) cx_panic_capacity();
    note_progress(r);
    return 0;
}

static int run_local_on(request* r, lconn* c, cx_u64 deadline, cx_u64 t0) {
    r->times[T_CONNECT] = (now_ms() - t0) * 1000000;
    r->connected = 1;
    /* The request. */
    bytes q = {0};
    int ok = add(&q, r->method, strlen(r->method)) && add(&q, " ", 1) && add(&q, r->target, strlen(r->target)) &&
             add(&q, " HTTP/1.1\r\n", 11);
    if (!has_header(r->head, "host")) ok = ok && add(&q, "Host: localhost\r\n", 17);
    if (!has_header(r->head, "user-agent")) ok = ok && add(&q, "User-Agent: Calx\r\n", 18);
    ok = ok && add(&q, r->head, strlen(r->head));
    if (r->with_body && !has_header(r->head, "content-length")) {
        char cl[48];
        snprintf(cl, sizeof cl, "Content-Length: %llu\r\n", (unsigned long long)r->body_len);
        ok = ok && add(&q, cl, strlen(cl));
    }
    ok = ok && add(&q, "Connection: close\r\n\r\n", 21);
    if (!ok) cx_panic_capacity();
    int e = l_write_all(c, q.p, q.len, deadline);
    free(q.p);
    if (!e && r->body_len && r->from_path) {
        /* From the file, in parts, as it's read (CLX-546). */
        char* chunk = malloc(65536);
        if (!chunk) cx_panic_capacity();
        for (cx_u64 at = 0; at < r->body_len && !e; at += 65536) {
            size_t n = r->body_len - at < 65536 ? (size_t)(r->body_len - at) : 65536;
            e = source_read(r, at, chunk, n);
            if (!e) e = l_write_all(c, chunk, n, deadline);
        }
        free(chunk);
    } else if (!e && r->body_len) {
        e = l_write_all(c, (const char*)r->body, r->body_len, deadline);
    }
    if (e) return e;
    /* The head, after any 1xx ones. */
    lread* b = malloc(sizeof *b);
    if (!b) cx_panic_capacity();
    b->at = b->len = 0;
    for (;;) {
        char* end = NULL;
        while (!(end = b->len > b->at ? find_in(b->buf + b->at, b->len - b->at, "\r\n\r\n") : NULL)) {
            if (b->len - b->at >= sizeof b->buf - 1) {
                free(b);
                return E_PROTOCOL;
            }
            int m = l_more(c, b, read_by(r, deadline));
            if (m != 1) {
                free(b);
                return m == -1 ? E_TIMEOUT : E_PROTOCOL;
            }
        }
        size_t hn = (size_t)(end - (b->buf + b->at)) + 4;
        r->raw.len = 0;
        if (!add(&r->raw, b->buf + b->at, hn)) cx_panic_capacity();
        b->at += hn;
        r->used = line_version(r->raw.p, r->raw.len);
        if (!r->used || r->raw.len < 12) {
            free(b);
            return E_PROTOCOL;
        }
        r->status = (cx_u32)((r->raw.p[9] - '0') * 100 + (r->raw.p[10] - '0') * 10 + (r->raw.p[11] - '0'));
        if (r->status >= 200 || r->status == 101) break;
    }
    r->lines.len = 0;
    set_reason(r, 1);
    if (!tidy_headers(r, 1)) cx_panic_capacity();
    r->times[T_FIRST_BYTE] = (now_ms() - t0) * 1000000;
    if ((e = file_open(r, r->status)) != 0) {
        free(b);
        return e;
    }
    note_progress(r);
    if (r->stream) {
        stream_head(r);
        deadline = FOREVER;
    }
    /* The body. */
    size_t vn = 0;
    const char* te = head_value(&r->raw, "transfer-encoding", &vn);
    int chunked = te && vn >= 7 && starts_ci(te + vn - 7, 7, "chunked");
    cx_u64 sized = content_length(&r->raw);
    int none = r->is_head || r->status == 204 || r->status == 304 || (r->status >= 100 && r->status < 200);
    e = 0;
    if (none) {
        /* no body */
    } else if (chunked) {
        for (;;) {
            char* nl;
            while (!(nl = b->len > b->at ? memchr(b->buf + b->at, '\n', b->len - b->at) : NULL)) {
                int m = l_more(c, b, read_by(r, deadline));
                if (m != 1) {
                    e = m == -1 ? E_TIMEOUT : E_PROTOCOL;
                    goto out;
                }
            }
            cx_u64 size = 0;
            int digits = 0;
            for (char* p = b->buf + b->at; p < nl && hex(*p) >= 0 && digits < 16; p++, digits++) size = size * 16 + (cx_u64)hex(*p);
            if (!digits) {
                e = E_PROTOCOL;
                goto out;
            }
            b->at = (size_t)(nl - b->buf) + 1;
            if (size == 0) break;
            while (size) {
                if (b->at == b->len) {
                    int m = l_more(c, b, read_by(r, deadline));
                    if (m != 1) {
                        e = m == -1 ? E_TIMEOUT : E_PROTOCOL;
                        goto out;
                    }
                }
                size_t take = b->len - b->at < size ? b->len - b->at : (size_t)size;
                if ((e = l_body(r, b->buf + b->at, take)) != 0) goto out;
                b->at += take;
                size -= take;
            }
            /* The chunk's CRLF. */
            while (b->len - b->at < 2) {
                int m = l_more(c, b, read_by(r, deadline));
                if (m != 1) {
                    e = m == -1 ? E_TIMEOUT : E_PROTOCOL;
                    goto out;
                }
            }
            b->at += 2;
        }
    } else {
        cx_u64 left = sized ? sized - 1 : (cx_u64)-1;
        for (;;) {
            size_t here = b->len - b->at;
            if (here > left) here = (size_t)left;
            if ((e = l_body(r, b->buf + b->at, here)) != 0) goto out;
            b->at += here;
            left -= here;
            if (!left) break;
            int m = l_more(c, b, read_by(r, deadline));
            if (m == 0 && !sized) break;
            if (m != 1) {
                e = m == -1 ? E_TIMEOUT : E_PROTOCOL;
                goto out;
            }
        }
    }
out:
    free(b);
    r->times[T_TOTAL] = (now_ms() - t0) * 1000000;
    if (e == E_PROTOCOL && __atomic_load_n(&r->cancel, __ATOMIC_ACQUIRE)) e = E_OS;
    return e;
}

static void run_local(request* r) {
    cx_u64 t0 = now_ms();
    cx_u64 deadline = t0 + r->timeout_ms;
    lconn c;
    memset(&c, 0, sizeof c);
#ifdef _WIN32
    c.cancel = &r->cancel;
#else
    c.fd = -1;
#endif
    cx_u64 connect_by = r->connect_ms && t0 + r->connect_ms < deadline ? t0 + r->connect_ms : deadline;
    int e = l_open(r, &c, connect_by);
    if (e == E_TIMEOUT) e = timed_out(r);
    if (!e) {
        /* The program's thread closes a stream through it. */
        if (r->stream) stream_lock(r);
        int closed = __atomic_load_n(&r->cancel, __ATOMIC_ACQUIRE);
#ifdef _WIN32
        r->lh = (intptr_t)c.h;
#else
        r->lh = c.fd;
#endif
        if (r->stream) stream_unlock(r);
        e = closed ? E_OS : run_local_on(r, &c, deadline, t0);
        if (r->stream) stream_lock(r);
        r->lh = -1;
        if (r->stream) stream_unlock(r);
    }
    l_close(&c);
    if (e) r->error = e;
}

/* Ends a local stream's transfer from the program's thread, which then waits for it. */
static void local_cancel(request* r) {
    stream_lock(r);
    intptr_t h = r->lh;
    stream_signal(r);
#ifdef _WIN32
    if (h != -1) CancelIoEx((HANDLE)h, NULL);
#else
    if (h >= 0) shutdown((int)h, SHUT_RDWR);
#endif
    stream_unlock(r);
}

#endif

/* --- downloads to a file (CLX-356) --------------------------------------------------------- *
 *
 * A GET whose body goes to a file as it comes, rather than into memory. The file is opened once
 * the response's status is known: a 200 writes it from the start, and a 206, the answer to a
 * resumed download's Range, from where it ended, once its Content-Range says it starts there. Any
 * other status leaves the file alone, and up to FILE_KEEP bytes of its body are kept, so the
 * program can see what the server said. */

#define FILE_KEEP ((size_t)1 << 20)

/* How long the file at `path` is, or 0 if there's none. */
static cx_u64 file_size(const char* path) {
#ifdef _WIN32
    wchar_t* w = widen(path);
    WIN32_FILE_ATTRIBUTE_DATA a;
    BOOL ok = GetFileAttributesExW(w, GetFileExInfoStandard, &a);
    free(w);
    if (!ok || (a.dwFileAttributes & FILE_ATTRIBUTE_DIRECTORY)) return 0;
    return (cx_u64)a.nFileSizeHigh << 32 | a.nFileSizeLow;
#else
    struct stat s;
    if (stat(path, &s) != 0 || !S_ISREG(s.st_mode)) return 0;
    return (cx_u64)s.st_size;
#endif
}

static int file_open(request* r, cx_u32 status) {
    if (!r->to_path || r->file_state) return 0;
    if (status != 200 && status != 206) {
        r->file_state = 2;
        return 0;
    }
    cx_u64 at = 0;
    if (status == 206) {
        /* "bytes START-END/LENGTH", whose START must be where the file ends. */
        size_t n = 0, i = 6;
        const char* v = head_value(&r->raw, "content-range", &n);
        int digits = 0;
        if (v && n > 6 && starts_ci(v, n, "bytes ")) {
            for (; i < n && v[i] >= '0' && v[i] <= '9' && digits < 19; i++, digits++) at = at * 10 + (cx_u64)(v[i] - '0');
        }
        if (!digits || i >= n || v[i] != '-' || at != r->offset) return E_PROTOCOL;
    }
#ifdef _WIN32
    wchar_t* w = widen(r->to_path);
    HANDLE f = CreateFileW(w, GENERIC_WRITE, FILE_SHARE_READ, NULL, at ? OPEN_ALWAYS : CREATE_ALWAYS, FILE_ATTRIBUTE_NORMAL, NULL);
    free(w);
    LARGE_INTEGER to;
    to.QuadPart = (LONGLONG)at;
    if (f == INVALID_HANDLE_VALUE || !SetFilePointerEx(f, to, NULL, FILE_BEGIN) || !SetEndOfFile(f)) {
        r->code = (cx_i32)GetLastError();
        if (f != INVALID_HANDLE_VALUE) CloseHandle(f);
        return E_FILE;
    }
#else
    int f = open(r->to_path, O_WRONLY | O_CREAT | O_CLOEXEC | (at ? 0 : O_TRUNC), 0666);
    if (f < 0 || (at && (ftruncate(f, (off_t)at) != 0 || lseek(f, (off_t)at, SEEK_SET) < 0))) {
        r->code = errno;
        if (f >= 0) close(f);
        return E_FILE;
    }
#endif
    r->file = f;
    r->file_state = 1;
    r->file_base = at;
    return 0;
}

/* Some of a download's body, `r->status` being its response's: to the file, or kept, up to
 * FILE_KEEP, if it isn't the file's. 0, or the error. */
static int body_take(request* r, const void* p, size_t n) {
    int e = file_open(r, r->status);
    if (e) return e;
    if (r->file_state == 1) {
        const char* at = p;
        size_t left = n;
        while (left) {
#ifdef _WIN32
            DWORD put = 0;
            if (!WriteFile(r->file, at, left > 0x40000000 ? 0x40000000 : (DWORD)left, &put, NULL)) {
                r->code = (cx_i32)GetLastError();
                return E_FILE;
            }
#else
            ssize_t put = write(r->file, at, left);
            if (put < 0 && errno == EINTR) continue;
            if (put < 0) {
                r->code = errno;
                return E_FILE;
            }
#endif
            at += put, left -= (size_t)put;
        }
        r->written += n;
    } else {
        if (r->data.len >= FILE_KEEP) return 0;
        if (n > FILE_KEEP - r->data.len) n = FILE_KEEP - r->data.len;
        if (!add(&r->data, p, n)) cx_panic_capacity();
    }
    note_progress(r);
    return 0;
}

/* --- request bodies from a file (CLX-546) -------------------------------------------------- *
 *
 * A request whose body is a file's, read as it's sent rather than held in memory. The file is
 * opened as the request starts, on the program's thread, so one that's missing or can't be read
 * fails the request with E_FILE before anything is sent, and its length then is the body's
 * Content-Length. It's read by offset, so a redirect that keeps the body (307, 308) reads it again
 * from the start. A file that has got shorter since fails the request with E_FILE and code 0. */

static int source_open(request* r, const cx_u8* path, cx_usize len) {
    r->from_path = dup_text((const char*)path, len);
#ifdef _WIN32
    wchar_t* w = widen(r->from_path);
    HANDLE f = CreateFileW(w, GENERIC_READ, FILE_SHARE_READ | FILE_SHARE_WRITE, NULL, OPEN_EXISTING,
                           FILE_ATTRIBUTE_NORMAL | FILE_FLAG_SEQUENTIAL_SCAN, NULL);
    free(w);
    LARGE_INTEGER size;
    if (f == INVALID_HANDLE_VALUE || !GetFileSizeEx(f, &size)) {
        r->code = (cx_i32)GetLastError();
        if (f != INVALID_HANDLE_VALUE) CloseHandle(f);
        return E_FILE;
    }
    r->src = f;
    r->body_len = (size_t)size.QuadPart;
#else
    /* Not waiting on a FIFO, which isn't a file to send. */
    int f = open(r->from_path, O_RDONLY | O_CLOEXEC | O_NONBLOCK);
    struct stat s;
    if (f < 0 || fstat(f, &s) != 0) {
        r->code = errno;
        if (f >= 0) close(f);
        return E_FILE;
    }
    if (!S_ISREG(s.st_mode)) {
        r->code = S_ISDIR(s.st_mode) ? EISDIR : EINVAL;
        close(f);
        return E_FILE;
    }
    r->src = f;
    r->body_len = (size_t)s.st_size;
#endif
    return 0;
}

#ifndef CX_IOS
static int source_read(request* r, cx_u64 at, void* p, size_t n) {
    char* to = p;
    while (n) {
#ifdef _WIN32
        OVERLAPPED ov;
        memset(&ov, 0, sizeof ov);
        ov.Offset = (DWORD)at;
        ov.OffsetHigh = (DWORD)(at >> 32);
        DWORD got = 0;
        if (!ReadFile(r->src, to, n > 0x40000000 ? 0x40000000 : (DWORD)n, &got, &ov)) {
            DWORD e = GetLastError();
            if (e != ERROR_HANDLE_EOF) {
                r->code = (cx_i32)e;
                return E_FILE;
            }
            got = 0;
        }
#else
        ssize_t got = pread(r->src, to, n, (off_t)at);
        if (got < 0 && errno == EINTR) continue;
        if (got < 0) {
            r->code = errno;
            return E_FILE;
        }
#endif
        if (got == 0) {
            r->code = 0;
            return E_FILE;
        }
        to += got, at += (cx_u64)got, n -= (size_t)got;
    }
    return 0;
}
#endif

static void source_close(request* r) {
#ifdef _WIN32
    if (r->src != INVALID_HANDLE_VALUE) CloseHandle(r->src);
    r->src = INVALID_HANDLE_VALUE;
#else
    if (r->src >= 0) close(r->src);
    r->src = -1;
#endif
}

/* Ends a download: a 200 or 206 with no body makes its file too, and the file is closed. A body
 * sent from a file is done with too. */
static void file_end(request* r) {
    source_close(r);
    if (!r->to_path) return;
    if (!r->error && !r->file_state) r->error = file_open(r, r->status);
    if (r->file_state == 1) {
#ifdef _WIN32
        if (r->file != INVALID_HANDLE_VALUE) CloseHandle(r->file);
        r->file = INVALID_HANDLE_VALUE;
#else
        if (r->file >= 0) close(r->file);
        r->file = -1;
#endif
    }
}

/* --- the calls std.http makes -------------------------------------------------------------- */

static void finish(request* r) {
#ifndef CX_IOS
    if (r->local) run_local(r);
    else
#endif
        run(r);
    file_end(r);
    __atomic_store_n(&r->state, 1, __ATOMIC_SEQ_CST);
    if (r->stream) stream_tell(r);
    else request_tell(r);
}

#ifdef _WIN32
static DWORD WINAPI thread_main(LPVOID p) {
    finish(p);
    return 0;
}
#else
static void* thread_main(void* p) {
    finish(p);
    return NULL;
}
#endif

/* Starts a request with the method and the body, which a GET or a HEAD doesn't send. `method` is
 * a token and `head` the caller's header lines, each ending in "\r\n", which std.http has checked.
 * A stream's body is read as it comes. It follows up to `follow` redirects, and with 0, none. With
 * `to_path`, the body goes to that file, and with `resume`, from where the file ends, asked for with
 * Range (CLX-356). With `public_only`, every connection it makes must be to a public address
 * (CLX-694): libcurl's are checked as their sockets open, a local socket's is never public, and
 * WinHTTP and URLSession, which can't check, fail it with E_UNAVAILABLE. With `trust`, the
 * certificates std.http read from PEM, it trusts those in place of the system's (CLX-707); a
 * client that can't fails it with E_UNAVAILABLE rather than trust the system's. A request over a
 * local socket has no TLS for them. */
static cx_u64 begin(int stream, const cx_u8* method, cx_usize method_len, const cx_u8* url, cx_usize url_len, const cx_u8* head,
                    cx_usize head_len, const cx_u8* body, cx_usize body_len, cx_u32 timeout_ms, cx_usize limit, cx_u32 version,
                    cx_u32 follow, cx_u32 connect_ms, cx_u32 read_ms, const cx_u8* to_path, cx_usize to_len, int resume,
                    const cx_u8* from_path, cx_usize from_len, int public_only, const cx_u8* trust, cx_usize trust_len) {
    request* r = calloc(1, sizeof(request));
    if (!r) cx_panic_capacity();
    r->lh = -1;
#ifdef _WIN32
    r->file = INVALID_HANDLE_VALUE;
    r->src = INVALID_HANDLE_VALUE;
#else
    r->file = -1;
    r->src = -1;
#endif
    r->stream = stream;
    if (stream) stream_init(r);
    r->method = dup_text((const char*)method, method_len);
    r->is_head = strcmp(r->method, "HEAD") == 0;
    int is_get = strcmp(r->method, "GET") == 0, is_post = strcmp(r->method, "POST") == 0;
    r->with_body = !is_get && !r->is_head;
    r->custom = !is_get && !is_post && !r->is_head;
    r->version = version <= V_HTTP2_ONLY ? (int)version : V_HTTP1;
    r->follow = follow;
    r->public_only = public_only;
    if (trust_len) {
        r->trust = malloc(trust_len);
        if (!r->trust) cx_panic_capacity();
        memcpy(r->trust, trust, trust_len);
        r->trust_len = trust_len;
#ifdef _WIN32
        /* Made on the program's thread, which sets it as it closes the stream and frees it once
         * the request's thread has ended. run fails the request if it couldn't be made. */
        if (stream && !(r->stop = CreateEventW(NULL, TRUE, FALSE, NULL))) r->code = (cx_i32)GetLastError();
#endif
    }
    r->timeout_ms = timeout_ms;
    r->connect_ms = connect_ms;
    r->read_ms = read_ms;
    r->limit = limit;
    r->head = dup_text((const char*)head, head_len);
    if (to_path) {
        r->to_path = dup_text((const char*)to_path, to_len);
        r->offset = resume ? file_size(r->to_path) : 0;
        if (r->offset) {
            char range[64];
            int n = snprintf(range, sizeof range, "Range: bytes=%llu-\r\n", (unsigned long long)r->offset);
            char* more = malloc(head_len + (size_t)n + 1);
            if (!more) cx_panic_capacity();
            memcpy(more, r->head, head_len);
            memcpy(more + head_len, range, (size_t)n + 1);
            free(r->head);
            r->head = more;
        }
    }
    if (body_len) {
        r->body = malloc(body_len);
        if (!r->body) cx_panic_capacity();
        memcpy(r->body, body, body_len);
    }
    r->body_len = body_len;
    if (from_path) {
        /* Before anything is sent, so a file that can't be read is the request's error. */
        r->error = source_open(r, from_path, from_len);
        if (r->error) {
            r->state = 1;
            return table_add(&requests, r);
        }
    }
    if (!parse_url(r, (const char*)url, url_len)) {
        r->error = E_BAD_URL;
    } else if (r->local) {
        /* HTTP/1.1, on a thread of its own, written here; iOS has no local sockets to reach. */
#ifdef CX_IOS
        r->error = E_UNAVAILABLE;
#else
        if (r->version == V_HTTP2_ONLY) r->error = E_UNAVAILABLE;
        else if (public_only) r->error = E_CONNECT;
#endif
        if (r->error) {
            r->state = 1;
            return table_add(&requests, r);
        }
        int e = cx_os_thread(&r->thread, thread_main, r);
        if (e == 0) r->started = 1;
        else r->error = E_OS, r->code = (cx_i32)e, r->state = 1;
        return table_add(&requests, r);
    }
#if defined(_WIN32) || defined(CX_IOS)
    /* WinHTTP and URLSession speak HTTP/2 over TLS alone, not h2c. */
    else if (r->version == V_HTTP2_ONLY && !r->https) {
        r->error = E_UNAVAILABLE;
    }
    /* Neither has a hook that sees the address before it connects (CLX-695). */
    else if (public_only) {
        r->error = E_UNAVAILABLE;
    }
#ifdef _WIN32
    /* WinHTTP shares an HTTP/2 connection between the requests to a host, so one with `trust` is
     * made in HTTP/1.1, on a connection that isn't kept for another (see trust_check). */
    else if (r->trust && r->version == V_HTTP2_ONLY) {
        r->error = E_UNAVAILABLE;
    } else if (r->trust) {
        r->version = V_HTTP1;
    }
#endif
#else
    else {
        once(&curl_state, curl_load);
        if (!curl_loaded || (r->version == V_HTTP2_ONLY && !curl_http2)) r->error = E_UNAVAILABLE;
        /* A libcurl older than 7.77, or whose TLS library can't take certificates from memory. */
        else if (r->trust && !curl_blobs) r->error = E_UNAVAILABLE;
    }
#endif
    if (r->error) {
        r->state = 1;
        return table_add(&requests, r);
    }
#ifdef _WIN32
    int e = cx_os_thread(&r->thread, thread_main, r);
    if (e == 0) {
        r->started = 1;
    } else {
        r->error = E_OS, r->code = (cx_i32)e, r->state = 1;
    }
#else
    if (transfer(r)) return table_add(&requests, r);
    if (stream) {
        /* A libcurl older than 7.28, with no transfer thread to close a stream on. */
        r->error = E_UNAVAILABLE, r->state = 1;
        return table_add(&requests, r);
    }
    int e = cx_os_thread(&r->thread, thread_main, r);
    if (e == 0) {
        r->started = 1;
    } else {
        r->error = E_OS, r->code = e, r->state = 1;
    }
#endif
    return table_add(&requests, r);
}

cx_u64 cx_http_start(const cx_u8* method, cx_usize method_len, const cx_u8* url, cx_usize url_len, const cx_u8* head,
                     cx_usize head_len, const cx_u8* body, cx_usize body_len, cx_u32 timeout_ms, cx_usize limit, cx_u32 version,
                     cx_u32 follow, cx_u32 connect_ms, cx_u32 read_ms, cx_u32 public_only, const cx_u8* trust, cx_usize trust_len) {
    return begin(0, method, method_len, url, url_len, head, head_len, body, body_len, timeout_ms, limit, version, follow, connect_ms,
                 read_ms, NULL, 0, 0, NULL, 0, public_only != 0, trust, trust_len);
}

/* Starts a GET whose body goes to the file at `path` as it comes, from where the file ends with
 * `resume` (CLX-356). */
cx_u64 cx_http_download(const cx_u8* url, cx_usize url_len, const cx_u8* head, cx_usize head_len, const cx_u8* path, cx_usize path_len,
                        cx_u32 resume, cx_u32 timeout_ms, cx_u32 version, cx_u32 follow, cx_u32 connect_ms, cx_u32 read_ms,
                        cx_u32 public_only, const cx_u8* trust, cx_usize trust_len) {
    return begin(0, (const cx_u8*)"GET", 3, url, url_len, head, head_len, NULL, 0, timeout_ms, (cx_usize)-1, version, follow, connect_ms,
                 read_ms, path, path_len, resume != 0, NULL, 0, public_only != 0, trust, trust_len);
}

/* Starts a request with `method` whose body is the file at `path`, read as it's sent (CLX-546). */
cx_u64 cx_http_upload(const cx_u8* method, cx_usize method_len, const cx_u8* url, cx_usize url_len, const cx_u8* head, cx_usize head_len,
                      const cx_u8* path, cx_usize path_len, cx_u32 timeout_ms, cx_usize limit, cx_u32 version, cx_u32 follow,
                      cx_u32 connect_ms, cx_u32 read_ms, cx_u32 public_only, const cx_u8* trust, cx_usize trust_len) {
    return begin(0, method, method_len, url, url_len, head, head_len, NULL, 0, timeout_ms, limit, version, follow, connect_ms, read_ms,
                 NULL, 0, 0, path, path_len, public_only != 0, trust, trust_len);
}

/* --- streams (CLX-459) --------------------------------------------------------------------- */

/* Starts a request whose body the program reads as it comes, as `cx_http_start` starts one, with
 * no limit on its body, and `timeout_ms` for its headers alone. */
cx_u64 cx_http_open(const cx_u8* method, cx_usize method_len, const cx_u8* url, cx_usize url_len, const cx_u8* head,
                    cx_usize head_len, const cx_u8* body, cx_usize body_len, cx_u32 timeout_ms, cx_u32 version, cx_u32 follow,
                    cx_u32 connect_ms, const cx_u8* trust, cx_usize trust_len) {
    return begin(1, method, method_len, url, url_len, head, head_len, body, body_len, timeout_ms, (cx_usize)-1, version, follow,
                 connect_ms, 0, NULL, 0, 0, NULL, 0, 0, trust, trust_len);
}

/* Waits for the stream's headers, and gives 0 once they've come, or what went wrong if it
 * finished without them. */
cx_i32 cx_http_stream_head(cx_u64 h) {
    request* r = request_of(h);
    stream_lock(r);
    while (!__atomic_load_n(&r->head_ready, __ATOMIC_ACQUIRE) && !__atomic_load_n(&r->state, __ATOMIC_ACQUIRE)) stream_sleep(r, FOREVER);
    stream_unlock(r);
    if (__atomic_load_n(&r->head_ready, __ATOMIC_ACQUIRE)) return 0;
    return r->error ? r->error : E_PROTOCOL;
}

/* Takes what has come of the stream's body, waiting up to `timeout_ms` for some, forever if it's
 * negative: 1 if it took some, which `cx_http_taken` gives; 0 if none came in the time; 2 if the
 * body has ended; or, if it ended with an error, that error, negated. */
cx_i32 cx_http_stream_read(cx_u64 h, cx_i64 timeout_ms) {
    request* r = request_of(h);
    cx_u64 deadline = timeout_ms < 0 ? FOREVER : now_ms() + (cx_u64)timeout_ms;
    stream_lock(r);
    while (!r->data.len && !__atomic_load_n(&r->state, __ATOMIC_ACQUIRE)) {
        if (!stream_sleep(r, deadline)) break;
    }
    if (r->data.len) {
        bytes t = r->taken;
        r->taken = r->data;
        r->data = t;
        r->data.len = 0;
#if defined(_WIN32)
        /* Its thread may be waiting for room. */
        stream_signal(r);
        stream_unlock(r);
#elif defined(CX_IOS)
        stream_unlock(r);
#else
        int resume = r->paused;
        stream_unlock(r);
        if (resume) stream_poke(r);
#endif
        return 1;
    }
    stream_unlock(r);
    if (!__atomic_load_n(&r->state, __ATOMIC_ACQUIRE)) return 0;
    return r->error ? -r->error : 2;
}

/* Whether some of the stream's body is waiting, or it has ended, so cx_http_stream_read won't
 * wait. */
cx_bool cx_http_stream_ready(cx_u64 h) {
    request* r = request_of(h);
    stream_lock(r);
    int ready = r->data.len > 0 || __atomic_load_n(&r->state, __ATOMIC_ACQUIRE);
    stream_unlock(r);
    return ready;
}

cx_usize cx_http_taken_len(cx_u64 h) { return request_of(h)->taken.len; }

void cx_http_taken(cx_u64 h, cx_u8* out) {
    request* r = request_of(h);
    if (r->taken.len) memcpy(out, r->taken.p, r->taken.len);
}

/* Closes the stream, whether or not it has finished, and lets it go: the connection is closed,
 * so the server hears that the program has stopped reading. */
void cx_http_stream_close(cx_u64 h) {
    request* r = request_of(h);
    if (!r) return;
    __atomic_store_n(&r->cancel, 1, __ATOMIC_RELEASE);
#ifndef CX_IOS
    if (r->local) {
        local_cancel(r);
        if (r->started) {
#ifdef _WIN32
            WaitForSingleObject(r->thread, INFINITE);
            CloseHandle(r->thread);
#else
            pthread_join(r->thread, NULL);
#endif
            r->started = 0;
        }
        table_remove(&requests, h);
        request_free(r);
        return;
    }
#endif
#ifdef _WIN32
    stream_lock(r);
    HINTERNET q = r->live;
    r->live = NULL;
    stream_signal(r);
    stream_unlock(r);
    /* Ends a WinHttpReadData, or any call on it, that its thread is waiting in. With `trust`, its
     * thread closes the handle itself, on `stop`. */
    if (q) WinHttpCloseHandle(q);
    if (r->stop) SetEvent(r->stop);
    if (r->started) {
        WaitForSingleObject(r->thread, INFINITE);
        CloseHandle(r->thread);
        r->started = 0;
    }
#else
    if (r->started == 2) {
#ifdef CX_IOS
        NSURLSessionDataTask* task = (NSURLSessionDataTask*)r->task;
        if (task) {
            [http_queue addOperationWithBlock:^{
                if (task_request(task)) [task cancel];
            }];
        }
#else
        stream_poke(r);
#endif
        pthread_mutex_lock(&done_lock);
        while (!__atomic_load_n(&r->state, __ATOMIC_ACQUIRE) || __atomic_load_n(&r->poke, __ATOMIC_ACQUIRE)) {
            pthread_cond_wait(&done_cond, &done_lock);
        }
        pthread_mutex_unlock(&done_lock);
        r->started = 0;
    }
#endif
    table_remove(&requests, h);
    request_free(r);
}

/* 1 if the request has finished, 0 if it's still running, and -1 if its response was taken. */
cx_i32 cx_http_done(cx_u64 h) {
    request* r = request_of(h);
    if (!r) return -1;
    return (cx_i32)__atomic_load_n(&r->state, __ATOMIC_ACQUIRE);
}

/* Waits for the request to finish, and gives what went wrong, 0 for nothing, or -1 if its
 * response was taken. */
cx_i32 cx_http_wait(cx_u64 h) {
    request* r = request_of(h);
    if (!r) return -1;
    if (r->started) {
#ifdef _WIN32
        WaitForSingleObject(r->thread, INFINITE);
        CloseHandle(r->thread);
#else
        if (r->started == 2) {
            pthread_mutex_lock(&done_lock);
            while (!__atomic_load_n(&r->state, __ATOMIC_ACQUIRE)) pthread_cond_wait(&done_cond, &done_lock);
            pthread_mutex_unlock(&done_lock);
        } else {
            pthread_join(r->thread, NULL);
        }
#endif
        r->started = 0;
    }
    return r->error;
}

/* The HTTP the response came in, 10, 11 or 20 for 1.0, 1.1 and 2, or 0 if it isn't known. */
cx_u32 cx_http_version(cx_u64 h) { return request_of(h)->used; }

/* The request's times, as T_ numbers them, in nanoseconds from its start, then 1 if it went over
 * a connection that was open already, else 0. */
void cx_http_times(cx_u64 h, cx_u64* out) {
    request* r = request_of(h);
    for (int i = 0; i < T_COUNT; i++) out[i] = r->times[i];
    out[T_COUNT] = (cx_u64)r->reused;
}

/* How much of the body has come so far, while the request runs or after, and its Content-Length
 * plus 1, or 0 if that isn't known yet or the response gives none. 0 for both if the response was
 * taken. */
cx_u64 cx_http_received(cx_u64 h) {
    request* r = request_of(h);
    return r ? __atomic_load_n(&r->received, __ATOMIC_RELAXED) : 0;
}

cx_u64 cx_http_expected(cx_u64 h) {
    request* r = request_of(h);
    return r ? __atomic_load_n(&r->expected, __ATOMIC_RELAXED) : 0;
}

/* Has the request wake the poller `net` as it finishes (CLX-440). The poller is set before
 * `state` is looked at, and the thread that finishes it sets `state` before it looks for one, so
 * at least one of the two wakes it, and a finish while this runs is never missed. */
void cx_http_wake_on(cx_u64 h, cx_usize hooks, cx_u64 net) {
    request* r = request_of(h);
    if (!r) return;
    __atomic_store_n(&r->wake_hooks, hooks, __ATOMIC_RELEASE);
    __atomic_store_n(&r->wake_net, net, __ATOMIC_SEQ_CST);
    if (__atomic_load_n(&r->state, __ATOMIC_SEQ_CST)) ((const cx_net_hooks_t*)hooks)->wake(net);
}

/* The system's error code, for E_OS. */
cx_i32 cx_http_code(cx_u64 h) { return request_of(h)->code; }
cx_u32 cx_http_status(cx_u64 h) { return request_of(h)->status; }
cx_usize cx_http_head_len(cx_u64 h) { return request_of(h)->lines.len; }
cx_usize cx_http_body_len(cx_u64 h) { return request_of(h)->data.len; }
cx_usize cx_http_reason_len(cx_u64 h) { return request_of(h)->reason.len; }

void cx_http_reason(cx_u64 h, cx_u8* out) {
    request* r = request_of(h);
    if (r->reason.len) memcpy(out, r->reason.p, r->reason.len);
}

void cx_http_head(cx_u64 h, cx_u8* out) {
    request* r = request_of(h);
    if (r->lines.len) memcpy(out, r->lines.p, r->lines.len);
}

void cx_http_body(cx_u64 h, cx_u8* out) {
    request* r = request_of(h);
    if (r->data.len) memcpy(out, r->data.p, r->data.len);
}

/* Lets the request go, once it's been waited for. */
void cx_http_free(cx_u64 h) {
    request* r = request_of(h);
    table_remove(&requests, h);
    if (r) request_free(r);
}

/* --- WebSockets, behind std.http.websocket (CLX-320, CLX-395) ------------------------------- *
 *
 * A WebSocket client, RFC 6455. Each connection runs on a thread of its own, which connects,
 * makes the handshake, then reads messages into a queue the program takes them from, answering
 * pings and the server's close by itself. Text is checked to be UTF-8, and a message longer than
 * the limit, or anything that breaks the protocol, closes the connection with the code RFC 6455
 * gives for it. With a ping interval, the thread pings the server once nothing has come from it
 * for that long, and ends the connection if nothing comes in the ping timeout after, so one whose
 * server or network went away without a FIN, as a laptop's that slept, ends rather than looking
 * open for minutes (CLX-395).
 *
 * The handshake and the frames are written here, the same on every system, over a connection each
 * system makes its own way. On Linux and macOS libcurl makes it, TCP and TLS with the system's
 * certificate checks, in its connect-only mode, as libcurl's own WebSocket API is missing from
 * most systems' builds. On Windows Winsock makes it, with Schannel, the system's TLS, which checks
 * certificates as WinHTTP does: WinHTTP's own WebSocket API can't send a ping, never shows one,
 * and takes no receive timeout once it's open, so with it a dead connection can't be told from a
 * quiet one. The thread does all the reading and writing, as TLS allows one thread at a time on a
 * connection. What the program sends goes into a queue for it, and a byte down a pipe, or an event
 * on Windows, wakes it. */

/* Beyond std.http's: the server answered the handshake with another status, and the connection
 * is closed, with the code and reason of the close. */
enum { E_REFUSED = 10, E_CLOSED = 11 };
enum { WS_CONNECTING, WS_OPEN, WS_CLOSED };
enum { OP_CONTINUE = 0, OP_TEXT = 1, OP_BINARY = 2, OP_CLOSE = 8, OP_PING = 9, OP_PONG = 10 };
/* Close codes, RFC 6455 section 7.4.1. */
enum { CLOSE_NORMAL = 1000, CLOSE_PROTOCOL = 1002, CLOSE_NO_STATUS = 1005, CLOSE_ABNORMAL = 1006, CLOSE_NOT_UTF8 = 1007,
       CLOSE_TOO_BIG = 1009, CLOSE_SERVER_ERROR = 1011 };

typedef struct ws_message {
    struct ws_message* next;
    int kind; /* OP_TEXT or OP_BINARY */
    size_t len;
    cx_u8 data[];
} ws_message;

typedef struct {
    char *url, *host, *target, *head;
    unsigned port;
    int tls;
    cx_u32 timeout_ms;
    size_t limit;
    cx_u32 ping_interval_ms; /* 0 for no pings */
    cx_u32 ping_timeout_ms;
#ifdef _WIN32
    SRWLOCK mu;
    CONDITION_VARIABLE cv;
    HANDLE thread;
    HANDLE wake; /* the event that wakes the thread */
#else
    pthread_mutex_t mu;
    pthread_cond_t cv;
    pthread_t thread;
    int wake[2]; /* the pipe that wakes the thread */
#endif
    int started;
    /* The rest is under `mu`. */
    int state;
    int error;           /* once closed: E_CLOSED, or what went wrong */
    cx_i32 code;         /* the system's code, for E_OS */
    cx_u32 status;       /* the handshake's status, for E_REFUSED */
    cx_u32 close_code;   /* for E_CLOSED */
    bytes close_reason;
    bytes protocol;      /* the Sec-WebSocket-Protocol the server chose */
    ws_message *first, *last;
    bytes taken;         /* the message `cx_http_ws_receive` took */
    bytes out;           /* what the program sends: for each message, its opcode, its length as 8 bytes, then it */
    int closing;         /* the program called close, with this code and reason */
    cx_u32 my_code;
    bytes my_reason;
    cx_u64 heard_ms;     /* when anything last came from the server, in ws_now_ms's milliseconds, once open */
    int woken;           /* cx_http_ws_wake was called, and no receive has given 0 for it yet */
    /* The poller cx_http_ws_wake_on asked to be woken as messages come, 0 for none, and the hooks
     * to wake it with (CLX-440). */
    cx_usize wake_hooks;
    cx_u64 wake_net;
    size_t held;         /* bytes queued for the program */
    size_t sending;      /* bytes the program sent that the connection hasn't taken yet */
    /* For std.net.tls (CLX-556): the connection's bytes go as they are, with no WebSocket made over
     * it. The certificates it trusts in place of the system's are as a request's (CLX-707). Then
     * what its handshake agreed, which each system's ws_connect finds before the connection is
     * open: the certificates the server sent, its own first, in DER each after its length in 3
     * bytes, and TLS's own numbers for the version and the cipher, 0 where the system won't say. */
    int raw;
    cx_i64 given;        /* a connected socket to make TLS over, until what makes it has it; or -1 (see cx_http_tls_start) */
    /* `judge`: the program says whether it takes the server's certificate, in place of the system's checks. `asking`
     * is 1 once the handshake is done and it's to say, and 2 once it took it. Nothing has been sent by then, and
     * nothing that came is given out. */
    int judge, asking;
    cx_u8* trust;
    size_t trust_len;
    bytes certs;
    cx_u32 tls_version, tls_cipher;
} wsock;

/* One more certificate the server sent. */
static void tls_cert(wsock* w, const void* der, size_t n) {
    cx_u8 head[3] = {(cx_u8)(n >> 16), (cx_u8)(n >> 8), (cx_u8)n};
    if (n >> 24) return;
    if (!add(&w->certs, head, 3) || !add(&w->certs, der, n)) cx_panic_capacity();
}

static cx_u64 ws_now_ms(void) {
#ifdef _WIN32
    return GetTickCount64();
#else
    struct timespec t;
    clock_gettime(CLOCK_MONOTONIC, &t);
    return (cx_u64)t.tv_sec * 1000 + (cx_u64)t.tv_nsec / 1000000;
#endif
}

#define WS_FOREVER ((cx_u64)-1)

#ifdef _WIN32
static void ws_init_lock(wsock* w) {
    InitializeSRWLock(&w->mu);
    InitializeConditionVariable(&w->cv);
}
static void ws_lock(wsock* w) { AcquireSRWLockExclusive(&w->mu); }
static void ws_unlock(wsock* w) { ReleaseSRWLockExclusive(&w->mu); }
static void ws_signal(wsock* w) { WakeAllConditionVariable(&w->cv); }
/* Waits, holding `mu`, for a signal or `deadline`, in ws_now_ms's milliseconds: 0 once it's past. */
static int ws_sleep(wsock* w, cx_u64 deadline) {
    DWORD ms = INFINITE;
    if (deadline != WS_FOREVER) {
        cx_u64 now = ws_now_ms();
        if (now >= deadline) return 0;
        ms = deadline - now > 0x7FFFFFFF ? 0x7FFFFFFF : (DWORD)(deadline - now);
    }
    SleepConditionVariableSRW(&w->cv, &w->mu, ms, 0);
    return 1;
}
#else
static void ws_init_lock(wsock* w) {
    pthread_mutex_init(&w->mu, NULL);
    pthread_condattr_t a;
    pthread_condattr_init(&a);
#ifndef __APPLE__
    pthread_condattr_setclock(&a, CLOCK_MONOTONIC);
#endif
    pthread_cond_init(&w->cv, &a);
    pthread_condattr_destroy(&a);
}
static void ws_lock(wsock* w) { pthread_mutex_lock(&w->mu); }
static void ws_unlock(wsock* w) { pthread_mutex_unlock(&w->mu); }
static void ws_signal(wsock* w) { pthread_cond_broadcast(&w->cv); }
static int ws_sleep(wsock* w, cx_u64 deadline) {
    if (deadline == WS_FOREVER) {
        pthread_cond_wait(&w->cv, &w->mu);
        return 1;
    }
    cx_u64 now = ws_now_ms();
    if (now >= deadline) return 0;
    cx_u64 ms = deadline - now;
#ifdef __APPLE__
    struct timespec rel = {(time_t)(ms / 1000), (long)(ms % 1000) * 1000000};
    pthread_cond_timedwait_relative_np(&w->cv, &w->mu, &rel);
#else
    struct timespec at;
    clock_gettime(CLOCK_MONOTONIC, &at);
    at.tv_sec += (time_t)(ms / 1000);
    at.tv_nsec += (long)(ms % 1000) * 1000000;
    if (at.tv_nsec >= 1000000000) at.tv_sec++, at.tv_nsec -= 1000000000;
    pthread_cond_timedwait(&w->cv, &w->mu, &at);
#endif
    return 1;
}
#endif

/* Closes the socket the program gave, unless whatever makes TLS over it has it by now and closes it
 * itself: one of the two does, and only one. */
static void ws_drop_given(wsock* w) {
    if (w->given < 0) return;
#ifdef _WIN32
    closesocket((SOCKET)w->given);
#else
    close((int)w->given);
#endif
    w->given = -1;
}

/* What's wrong with the socket the program gave, before anything is sent on it: 0, or an error. The
 * server has nothing to say between agreeing to TLS, which the program has read, and the
 * handshake's first message, which is the client's. Bytes that are there all the same would be
 * lost or taken for something they aren't: they came unencrypted, from anyone on the way. */
static int ws_early(wsock* w, cx_i32* code) {
    if (w->given < 0) return 0;
#ifdef _WIN32
    u_long waiting = 0;
    if (ioctlsocket((SOCKET)w->given, FIONREAD, &waiting) != 0) {
        *code = (cx_i32)WSAGetLastError();
        return E_OS;
    }
    return waiting ? E_TLS : 0;
#else
    char b;
    ssize_t n;
    do n = recv((int)w->given, &b, 1, MSG_PEEK | MSG_DONTWAIT);
    while (n < 0 && errno == EINTR);
    if (n > 0) return E_TLS;
    if (n == 0) return E_CLOSED;
    if (errno == EAGAIN || errno == EWOULDBLOCK) return 0;
    *code = errno;
    return E_OS;
#endif
}

static void ws_free(wsock* w) {
    for (ws_message* m = w->first; m;) {
        ws_message* next = m->next;
        free(m);
        m = next;
    }
    free(w->url), free(w->host), free(w->target), free(w->head);
    free(w->close_reason.p), free(w->protocol.p), free(w->taken.p), free(w->out.p), free(w->my_reason.p);
    free(w->trust), free(w->certs.p);
    ws_drop_given(w);
#ifdef _WIN32
    if (w->wake) CloseHandle(w->wake);
#else
    if (w->wake[0] >= 0) close(w->wake[0]);
    if (w->wake[1] >= 0) close(w->wake[1]);
    pthread_mutex_destroy(&w->mu);
    pthread_cond_destroy(&w->cv);
#endif
    free(w);
}

/* Wakes the poller the program asked to be woken as messages come, if it asked (CLX-440). Holds
 * `mu`, which keeps the two fields together. */
static void ws_tell(wsock* w) {
    if (w->wake_net) ((const cx_net_hooks_t*)w->wake_hooks)->wake(w->wake_net);
}

/* Ends the connection with `error`, unless it has ended already, and wakes the program. Holds `mu`. */
static void ws_end_locked(wsock* w, int error, cx_u32 close_code, const cx_u8* reason, size_t reason_len) {
    if (w->state == WS_CLOSED) return;
    w->state = WS_CLOSED;
    w->error = error;
    w->close_code = close_code;
    w->close_reason.len = 0;
    if (reason_len && !add(&w->close_reason, reason, reason_len)) cx_panic_capacity();
    ws_signal(w);
    ws_tell(w);
}

static void ws_end(wsock* w, int error, cx_u32 close_code, const cx_u8* reason, size_t reason_len) {
    ws_lock(w);
    ws_end_locked(w, error, close_code, reason, reason_len);
    ws_unlock(w);
}

static void ws_fail(wsock* w, int error, cx_i32 code) {
    ws_lock(w);
    if (w->state != WS_CLOSED) w->code = code;
    ws_end_locked(w, error, 0, NULL, 0);
    ws_unlock(w);
}

/* Adds a whole message the server sent to the queue. */
static void ws_deliver(wsock* w, int kind, const cx_u8* p, size_t n) {
    ws_message* m = malloc(sizeof(ws_message) + n);
    if (!m) cx_panic_capacity();
    m->next = NULL, m->kind = kind, m->len = n;
    if (n) memcpy(m->data, p, n);
    ws_lock(w);
    if (w->last) w->last->next = m;
    else w->first = m;
    w->last = m;
    w->held += n;
    ws_signal(w);
    ws_tell(w);
    ws_unlock(w);
}

/* Whether the bytes are UTF-8: no overlong forms, no surrogates, nothing past U+10FFFF. */
static int ws_utf8(const cx_u8* p, size_t n) {
    size_t i = 0;
    while (i < n) {
        cx_u8 c = p[i];
        if (c < 0x80) {
            i++;
            continue;
        }
        size_t len;
        cx_u32 cp, min;
        if (c >= 0xC2 && c <= 0xDF) len = 2, cp = c & 0x1F, min = 0x80;
        else if (c >= 0xE0 && c <= 0xEF) len = 3, cp = c & 0x0F, min = 0x800;
        else if (c >= 0xF0 && c <= 0xF4) len = 4, cp = c & 0x07, min = 0x10000;
        else return 0;
        if (n - i < len) return 0;
        for (size_t k = 1; k < len; k++) {
            if ((p[i + k] & 0xC0) != 0x80) return 0;
            cp = cp << 6 | (p[i + k] & 0x3F);
        }
        if (cp < min || cp > 0x10FFFF || (cp >= 0xD800 && cp <= 0xDFFF)) return 0;
        i += len;
    }
    return 1;
}

/* Whether a close frame may carry `code`: RFC 6455 section 7.4, with 1012 to 1014, which IANA
 * has registered since, and the codes for libraries and applications, 3000 to 4999. */
static int ws_close_code_ok(cx_u32 code) {
    if (code >= 3000 && code <= 4999) return 1;
    return code >= 1000 && code <= 1014 && code != 1004 && code != CLOSE_NO_STATUS && code != CLOSE_ABNORMAL;
}

/* Random bytes from the system, for the handshake's key and each frame's mask. */
static void ws_random(cx_u8* p, size_t n) {
#ifdef _WIN32
    if (BCryptGenRandom(NULL, p, (ULONG)n, BCRYPT_USE_SYSTEM_PREFERRED_RNG) != 0) {
        cx_panic_text("<websocket>", "the system gave no random bytes");
    }
#elif defined(__APPLE__)
    arc4random_buf(p, n);
#else
    while (n) {
        ssize_t got = cx_linux_random(p, n);
        if (got < 0) {
            if (errno == EINTR) continue;
            cx_panic_text("<websocket>", "the system gave no random bytes");
        }
        p += got, n -= (size_t)got;
    }
#endif
}

/* SHA-1, for checking the server's Sec-WebSocket-Accept. */
static void ws_sha1(const cx_u8* data, size_t n, cx_u8 out[20]) {
    cx_u32 h[5] = {0x67452301, 0xEFCDAB89, 0x98BADCFE, 0x10325476, 0xC3D2E1F0};
    size_t blocks = (n + 9 + 63) / 64;
    for (size_t b = 0; b < blocks; b++) {
        cx_u8 chunk[64];
        for (size_t i = 0; i < 64; i++) {
            size_t k = b * 64 + i;
            chunk[i] = k < n ? data[k] : k == n ? 0x80 : 0;
        }
        if (b == blocks - 1) {
            cx_u64 bits = (cx_u64)n * 8;
            for (int i = 0; i < 8; i++) chunk[63 - i] = (cx_u8)(bits >> (8 * i));
        }
        cx_u32 w[80];
        for (int i = 0; i < 16; i++) {
            w[i] = (cx_u32)chunk[4 * i] << 24 | (cx_u32)chunk[4 * i + 1] << 16 | (cx_u32)chunk[4 * i + 2] << 8 | chunk[4 * i + 3];
        }
        for (int i = 16; i < 80; i++) {
            cx_u32 x = w[i - 3] ^ w[i - 8] ^ w[i - 14] ^ w[i - 16];
            w[i] = x << 1 | x >> 31;
        }
        cx_u32 a = h[0], bb = h[1], c = h[2], d = h[3], e = h[4];
        for (int i = 0; i < 80; i++) {
            cx_u32 f, k;
            if (i < 20) f = (bb & c) | (~bb & d), k = 0x5A827999;
            else if (i < 40) f = bb ^ c ^ d, k = 0x6ED9EBA1;
            else if (i < 60) f = (bb & c) | (bb & d) | (c & d), k = 0x8F1BBCDC;
            else f = bb ^ c ^ d, k = 0xCA62C1D6;
            cx_u32 t = (a << 5 | a >> 27) + f + e + k + w[i];
            e = d, d = c, c = bb << 30 | bb >> 2, bb = a, a = t;
        }
        h[0] += a, h[1] += bb, h[2] += c, h[3] += d, h[4] += e;
    }
    for (int i = 0; i < 5; i++) {
        out[4 * i] = (cx_u8)(h[i] >> 24), out[4 * i + 1] = (cx_u8)(h[i] >> 16), out[4 * i + 2] = (cx_u8)(h[i] >> 8);
        out[4 * i + 3] = (cx_u8)h[i];
    }
}

static void ws_base64(const cx_u8* p, size_t n, char* out) {
    static const char digits[] = "ABCDEFGHIJKLMNOPQRSTUVWXYZabcdefghijklmnopqrstuvwxyz0123456789+/";
    size_t o = 0;
    for (size_t i = 0; i < n; i += 3) {
        cx_u32 v = (cx_u32)p[i] << 16 | (i + 1 < n ? (cx_u32)p[i + 1] << 8 : 0) | (i + 2 < n ? p[i + 2] : 0);
        out[o++] = digits[v >> 18 & 63];
        out[o++] = digits[v >> 12 & 63];
        out[o++] = i + 1 < n ? digits[v >> 6 & 63] : '=';
        out[o++] = i + 2 < n ? digits[v & 63] : '=';
    }
    out[o] = 0;
}

/* A frame from the client, which RFC 6455 has masked by 4 random bytes, onto `out`. */
static void ws_frame(bytes* out, int op, const cx_u8* p, size_t n) {
    cx_u8 head[14];
    size_t k = 0;
    head[k++] = (cx_u8)(0x80 | op);
    if (n < 126) {
        head[k++] = (cx_u8)(0x80 | n);
    } else if (n < 65536) {
        head[k++] = 0x80 | 126, head[k++] = (cx_u8)(n >> 8), head[k++] = (cx_u8)n;
    } else {
        head[k++] = 0x80 | 127;
        for (int i = 7; i >= 0; i--) head[k++] = (cx_u8)((cx_u64)n >> (8 * i));
    }
    cx_u8* mask = head + k;
    ws_random(mask, 4);
    k += 4;
    if (!add(out, head, k) || !grow(out, n)) cx_panic_capacity();
    cx_u8* to = (cx_u8*)out->p + out->len;
    for (size_t i = 0; i < n; i++) to[i] = p[i] ^ mask[i & 3];
    out->len += n;
}

/* A close frame with `code` and `reason`, or none for CLOSE_NO_STATUS. */
static void ws_close_frame(bytes* out, cx_u32 code, const cx_u8* reason, size_t reason_len) {
    cx_u8 body[125];
    size_t n = 0;
    if (code != CLOSE_NO_STATUS) {
        if (reason_len > 123) reason_len = 123;
        body[0] = (cx_u8)(code >> 8), body[1] = (cx_u8)code;
        if (reason_len) memcpy(body + 2, reason, reason_len);
        n = 2 + reason_len;
    }
    ws_frame(out, OP_CLOSE, body, n);
}

/* The decimal digits of `port`. */
static void ws_port_text(unsigned port, char out[8]) {
    char digits[6];
    int k = 0;
    do {
        digits[k++] = (char)('0' + port % 10);
        port /= 10;
    } while (port && k < 5);
    for (int i = 0; i < k; i++) out[i] = digits[k - 1 - i];
    out[k] = 0;
}

/* The value of the header `name` in the handshake's response `head`, or NULL, with its length. */
static const char* ws_header(const char* head, size_t n, const char* name, size_t* len) {
    size_t k = strlen(name), i = 0;
    while (i < n) {
        size_t s = i;
        while (i < n && head[i] != '\n') i++;
        size_t e = i++;
        if (e > s && head[e - 1] == '\r') e--;
        if (e - s > k && head[s + k] == ':' && starts_ci(head + s, k, name)) {
            size_t vs = s + k + 1;
            while (vs < e && (head[vs] == ' ' || head[vs] == '\t')) vs++;
            while (e > vs && (head[e - 1] == ' ' || head[e - 1] == '\t')) e--;
            *len = e - vs;
            return head + vs;
        }
    }
    return NULL;
}

/* Whether the comma-separated `list` has `token`, in any case. */
static int ws_has_token(const char* list, size_t n, const char* token) {
    size_t k = strlen(token), i = 0;
    while (i < n) {
        while (i < n && (list[i] == ' ' || list[i] == '\t' || list[i] == ',')) i++;
        size_t s = i;
        while (i < n && list[i] != ',') i++;
        size_t e = i;
        while (e > s && (list[e - 1] == ' ' || list[e - 1] == '\t')) e--;
        if (e - s == k && starts_ci(list + s, k, token)) return 1;
    }
    return 0;
}

/* Each system's connection, `ws_link`, gives the rest of the client these:
 *
 *   ws_connect(w, l, deadline, &code)  makes the connection, TCP and TLS for wss://, by
 *                                      `deadline`: 0, or what went wrong and the system's code
 *   ws_send_some(l, out, &at)          sends what's in `out` from `at`, as far as the connection
 *                                      takes it now: 0 if it failed
 *   ws_unsent(l)                       whether the connection holds bytes it hasn't sent yet
 *   ws_recv_some(l, in)                reads what has come onto `in`, about a MiB of it at most, so
 *                                      a server that never pauses doesn't hold up what's to be
 *                                      sent: 1 if anything came, 0 if nothing has, -1 if the server
 *                                      ended the connection or it failed, after what came before
 *                                      the end
 *   ws_poll(w, l, reading, writing, deadline)
 *                                      waits for the connection, to read, to write, or both, for
 *                                      the program's wake, or for `deadline`
 *   ws_disconnect(l)                   closes it and lets it go */

#if defined(CX_IOS)

/* --- WebSockets' connections on Network.framework ------------------------------------------- *
 *
 * iOS has no libcurl to make the connection, so Network.framework makes it: TCP, and TLS for
 * wss://, with the system's certificate checks (CLX-410). It works by callbacks on a queue of its
 * own, so what comes is kept in `in` until the connection's thread reads it, and a byte down a
 * pipe wakes the thread when anything has come, the connection has ended, or a send has gone,
 * which `ws_poll` waits for beside the program's wake. A send hands its bytes over at once and
 * counts as unsent until Network.framework says it went, so a close waits for what was sent
 * before it. */

__asm__(".linker_option \"-framework\", \"Network\"");

/* The most that's kept of what came: past it the server's bytes wait until the thread has read. */
#define LINK_MOST ((size_t)4 << 20)

typedef struct ws_link_state {
    pthread_mutex_t mu;
    bytes in;        /* what's come and not been read */
    size_t sending;  /* bytes handed to a send that hasn't gone */
    int resting;     /* `in` is full, so nothing more is asked for until it's read */
    int ended;       /* the server ended its side, or the connection failed: nothing more will come */
    int broken;      /* the connection failed or was cancelled, or a send failed: nothing more goes */
    int pipe[2];     /* a byte down it says one of those happened */
    int refs;        /* the connection's thread, and each callback still to come */
} ws_link_state;

typedef struct {
    nw_connection_t conn;
    dispatch_queue_t queue;
    ws_link_state* s;
} ws_link;

static void link_poke(ws_link_state* s) {
    char b = 1;
    if (write(s->pipe[1], &b, 1) < 0) {
        /* The pipe is full, so the thread will wake anyway. */
    }
}

/* Lets one holder of the state go, and frees it after the last. */
static void link_release(ws_link_state* s) {
    pthread_mutex_lock(&s->mu);
    int last = --s->refs == 0;
    pthread_mutex_unlock(&s->mu);
    if (!last) return;
    close(s->pipe[0]), close(s->pipe[1]);
    free(s->in.p);
    pthread_mutex_destroy(&s->mu);
    free(s);
}

/* Reads what comes, into `in`, until the connection ends. */
static void link_receive(nw_connection_t conn, ws_link_state* s) {
    pthread_mutex_lock(&s->mu);
    s->refs++;
    pthread_mutex_unlock(&s->mu);
    nw_connection_receive(conn, 1, 65536, ^(dispatch_data_t content, nw_content_context_t context, bool complete, nw_error_t error) {
        (void)context;
        pthread_mutex_lock(&s->mu);
        if (content) {
            dispatch_data_apply(content, ^bool(dispatch_data_t region, size_t offset, const void* p, size_t n) {
                (void)region, (void)offset;
                if (!add(&s->in, p, n)) cx_panic_capacity_held();
                return true;
            });
        }
        /* On a stream, complete is the server's FIN. */
        int over = error != NULL || complete;
        if (over) s->ended = 1;
        if (error) s->broken = 1;
        s->resting = !over && s->in.len >= LINK_MOST;
        int more = !over && !s->resting;
        pthread_mutex_unlock(&s->mu);
        link_poke(s);
        if (more) link_receive(conn, s);
        link_release(s);
    });
}

/* What a Network.framework error means to std.http, with the system's code. */
static int link_error(nw_error_t e, cx_i32* code) {
    if (!e) {
        *code = 0;
        return E_CONNECT;
    }
    int c = nw_error_get_error_code(e);
    *code = c;
    switch (nw_error_get_error_domain(e)) {
    case nw_error_domain_dns: return E_RESOLVE;
    case nw_error_domain_tls: return E_TLS;
    case nw_error_domain_posix: return c == ETIMEDOUT ? E_TIMEOUT : c == ECONNREFUSED || c == EHOSTUNREACH || c == ENETUNREACH ? E_CONNECT : E_OS;
    default: return E_OS;
    }
}

/* What the handshake of `conn` agreed (CLX-556). */
static void tls_facts(wsock* w, nw_connection_t conn) {
    nw_protocol_definition_t tls = nw_protocol_copy_tls_definition();
    nw_protocol_metadata_t about = nw_connection_copy_protocol_metadata(conn, tls);
    nw_release(tls);
    if (!about) return;
    sec_protocol_metadata_t agreed = nw_tls_copy_sec_protocol_metadata(about);
    nw_release(about);
    w->tls_version = (cx_u32)sec_protocol_metadata_get_negotiated_tls_protocol_version(agreed);
    w->tls_cipher = (cx_u32)sec_protocol_metadata_get_negotiated_tls_ciphersuite(agreed);
    sec_protocol_metadata_access_peer_certificate_chain(agreed, ^(sec_certificate_t one) {
        SecCertificateRef cert = sec_certificate_copy_ref(one);
        CFDataRef der = SecCertificateCopyData(cert);
        tls_cert(w, CFDataGetBytePtr(der), (size_t)CFDataGetLength(der));
        CFRelease(der);
        CFRelease(cert);
    });
    sec_release(agreed);
}

/* Has TLS trust `anchors`, which the block keeps, and nothing else, for the host. */
static void tls_trust_only(nw_protocol_options_t options, NSArray* anchors, NSString* host) {
    sec_protocol_options_t tls = nw_tls_copy_sec_protocol_options(options);
    sec_protocol_options_set_verify_block(tls, ^(sec_protocol_metadata_t about, sec_trust_t given, sec_protocol_verify_complete_t done) {
        (void)about;
        SecTrustRef trust = sec_trust_copy_ref(given);
        SecPolicyRef policy = SecPolicyCreateSSL(true, (CFStringRef)host);
        bool ok = trust && policy && SecTrustSetPolicies(trust, policy) == errSecSuccess &&
                  SecTrustSetAnchorCertificates(trust, (CFArrayRef)anchors) == errSecSuccess &&
                  SecTrustSetAnchorCertificatesOnly(trust, true) == errSecSuccess && SecTrustSetNetworkFetchAllowed(trust, false) == errSecSuccess &&
                  SecTrustEvaluateWithError(trust, NULL);
        if (policy) CFRelease(policy);
        if (trust) CFRelease(trust);
        done(ok);
    }, dispatch_get_global_queue(QOS_CLASS_UTILITY, 0));
    sec_release(tls);
}

static int ws_connect(wsock* w, ws_link* l, cx_u64 deadline, cx_i32* code) {
    l->conn = NULL, l->queue = NULL;
    /* Network.framework only makes connections of its own. */
    if (w->given >= 0) {
        *code = 0;
        return E_UNAVAILABLE;
    }
    CFMutableArrayRef anchors = NULL;
    if (w->trust && !(anchors = trust_anchors(w->trust, w->trust_len))) {
        *code = 0;
        return E_TLS;
    }
    ws_link_state* s = calloc(1, sizeof *s);
    if (!s) cx_panic_capacity();
    if (pipe(s->pipe) != 0) {
        *code = errno;
        free(s);
        return E_OS;
    }
    for (int i = 0; i < 2; i++) {
        fcntl(s->pipe[i], F_SETFD, FD_CLOEXEC);
        fcntl(s->pipe[i], F_SETFL, fcntl(s->pipe[i], F_GETFL) | O_NONBLOCK);
    }
    pthread_mutex_init(&s->mu, NULL);
    s->refs = 2; /* the thread's, and the state handler's until the connection is cancelled */
    l->s = s;
    char port[8];
    ws_port_text(w->port, port);
    nw_endpoint_t at = nw_endpoint_create_host(w->host, port);
    nw_parameters_configure_protocol_block_t secured = w->tls ? NW_PARAMETERS_DEFAULT_CONFIGURATION : NW_PARAMETERS_DISABLE_PROTOCOL;
    NSString* named = anchors ? [[NSString alloc] initWithUTF8String:w->host] : nil;
    if (anchors) {
        secured = ^(nw_protocol_options_t options) {
            tls_trust_only(options, (NSArray*)anchors, named);
        };
    }
    if (w->judge) {
        /* The program is asked before anything is sent (see raw_talk). */
        secured = ^(nw_protocol_options_t options) {
            sec_protocol_options_t tls = nw_tls_copy_sec_protocol_options(options);
            sec_protocol_options_set_verify_block(tls, ^(sec_protocol_metadata_t about, sec_trust_t given, sec_protocol_verify_complete_t done) {
                (void)about, (void)given;
                done(true);
            }, dispatch_get_global_queue(QOS_CLASS_UTILITY, 0));
            sec_release(tls);
        };
    }
    nw_parameters_t params = nw_parameters_create_secure_tcp(secured, NW_PARAMETERS_DEFAULT_CONFIGURATION);
    [named release];
    if (anchors) CFRelease(anchors);
    /* No proxy, as the other systems' connections take none. */
    nw_parameters_set_prefer_no_proxy(params, true);
    l->conn = nw_connection_create(at, params);
    nw_release(at);
    nw_release(params);
    l->queue = dispatch_queue_create("calx.websocket", DISPATCH_QUEUE_SERIAL);
    nw_connection_set_queue(l->conn, l->queue);
    /* Its state, as it opens: 1 once ready, -1 once it failed, with the error. */
    __block int state = 0;
    __block nw_error_t failure = NULL;
    dispatch_semaphore_t changed = dispatch_semaphore_create(0);
    nw_connection_set_state_changed_handler(l->conn, ^(nw_connection_state_t now, nw_error_t error) {
        if (state != 0) {
            if (now == nw_connection_state_failed || now == nw_connection_state_cancelled) {
                pthread_mutex_lock(&s->mu);
                s->ended = s->broken = 1;
                pthread_mutex_unlock(&s->mu);
                link_poke(s);
            }
            if (now == nw_connection_state_cancelled) link_release(s);
            return;
        }
        if (now == nw_connection_state_ready) {
            state = 1;
        } else if (now == nw_connection_state_failed || now == nw_connection_state_cancelled ||
                   (now == nw_connection_state_waiting && error)) {
            /* Waiting is what it does when it can't connect yet, as a refused port or no network
             * gives, which here is as good as failing. */
            if (error) failure = nw_retain(error);
            state = -1;
        } else {
            return;
        }
        dispatch_semaphore_signal(changed);
    });
    nw_connection_start(l->conn);
    cx_u64 now = ws_now_ms();
    long waited = now < deadline ? dispatch_semaphore_wait(changed, dispatch_time(DISPATCH_TIME_NOW, (int64_t)(deadline - now) * NSEC_PER_MSEC)) : 1;
    dispatch_release(changed);
    __block int opened = 0;
    __block nw_error_t why = NULL;
    dispatch_sync(l->queue, ^{
        opened = state;
        why = failure;
        if (state == 0) state = -1; /* what comes after is too late */
    });
    (void)waited;
    if (opened != 1) {
        int e = opened == 0 ? E_TIMEOUT : link_error(why, code);
        if (why) nw_release(why);
        nw_connection_cancel(l->conn);
        nw_release(l->conn);
        dispatch_release(l->queue);
        link_release(s);
        return e;
    }
    if (w->raw) tls_facts(w, l->conn);
    link_receive(l->conn, s);
    return 0;
}

static void ws_disconnect(ws_link* l) {
    ws_link_state* s = l->s;
    /* The end of what this side sends, a FIN, after everything sent before it, as closing a socket
     * gives on the other systems. Cancelling at once would reset the connection, which can lose the
     * close frame before it. Then the server's FIN is waited for, as RFC 6455 has the server close
     * first, for as long as a second. */
    pthread_mutex_lock(&s->mu);
    int broken = s->broken;
    if (!broken) s->sending++, s->refs++;
    pthread_mutex_unlock(&s->mu);
    if (!broken) {
        nw_connection_send(l->conn, NULL, NW_CONNECTION_FINAL_MESSAGE_CONTEXT, true, ^(nw_error_t error) {
            pthread_mutex_lock(&s->mu);
            s->sending--;
            if (error) s->broken = 1;
            pthread_mutex_unlock(&s->mu);
            link_poke(s);
            link_release(s);
        });
    }
    for (int i = 0; i < 100; i++) {
        pthread_mutex_lock(&s->mu);
        int busy = !s->broken && (s->sending > 0 || !s->ended);
        pthread_mutex_unlock(&s->mu);
        if (!busy) break;
        struct timespec ten = {0, 10000000};
        nanosleep(&ten, NULL);
    }
    nw_connection_cancel(l->conn);
    nw_release(l->conn);
    dispatch_release(l->queue);
    link_release(s);
}

/* Hands what's in `out` from `at` to the connection, while less than 4 MiB of it is still going. */
static int ws_send_some(ws_link* l, bytes* out, size_t* at) {
    ws_link_state* s = l->s;
    pthread_mutex_lock(&s->mu);
    int broken = s->broken;
    size_t room = s->sending < (4u << 20) ? (4u << 20) - s->sending : 0;
    pthread_mutex_unlock(&s->mu);
    if (broken && *at < out->len) return 0;
    size_t n = out->len - *at < room ? out->len - *at : room;
    if (n) {
        dispatch_data_t data = dispatch_data_create(out->p + *at, n, NULL, DISPATCH_DATA_DESTRUCTOR_DEFAULT);
        pthread_mutex_lock(&s->mu);
        s->sending += n;
        s->refs++;
        pthread_mutex_unlock(&s->mu);
        nw_connection_send(l->conn, data, NW_CONNECTION_DEFAULT_MESSAGE_CONTEXT, false, ^(nw_error_t error) {
            pthread_mutex_lock(&s->mu);
            s->sending -= n;
            if (error) s->ended = s->broken = 1;
            pthread_mutex_unlock(&s->mu);
            link_poke(s);
            link_release(s);
        });
        dispatch_release(data);
        *at += n;
    }
    if (*at == out->len) out->len = 0, *at = 0;
    return 1;
}

static int ws_unsent(ws_link* l) {
    pthread_mutex_lock(&l->s->mu);
    int some = l->s->sending > 0 && !l->s->broken;
    pthread_mutex_unlock(&l->s->mu);
    return some;
}

static int ws_recv_some(ws_link* l, bytes* in) {
    ws_link_state* s = l->s;
    pthread_mutex_lock(&s->mu);
    int got = s->in.len > 0, ended = s->ended;
    if (got) {
        if (!add(in, s->in.p, s->in.len)) cx_panic_capacity_held();
        s->in.len = 0;
    }
    int rested = s->resting;
    s->resting = 0;
    pthread_mutex_unlock(&s->mu);
    if (rested) link_receive(l->conn, s);
    return got ? 1 : ended ? -1 : 0;
}

static void ws_poll(wsock* w, ws_link* l, int reading, int writing, cx_u64 deadline) {
    (void)reading, (void)writing; /* what comes and a send that goes each poke the pipe */
    struct pollfd fds[2] = {{l->s->pipe[0], POLLIN, 0}, {w->wake[0], POLLIN, 0}};
    int ms = -1;
    if (deadline != WS_FOREVER) {
        cx_u64 now = ws_now_ms();
        ms = now >= deadline ? 0 : deadline - now > 0x7FFFFFFF ? 0x7FFFFFFF : (int)(deadline - now);
    }
    if (poll(fds, 2, ms) > 0) {
        char drain[64];
        if (fds[0].revents & POLLIN) {
            while (read(l->s->pipe[0], drain, sizeof drain) > 0) {
            }
        }
        if (fds[1].revents & POLLIN) {
            while (read(w->wake[0], drain, sizeof drain) > 0) {
            }
        }
    }
}

#elif !defined(_WIN32)

/* --- WebSockets' connections on libcurl ----------------------------------------------------- */

enum {
    O_CONNECT_ONLY = 141, O_SSL_VERIFYPEER = 64, O_SSL_VERIFYHOST = 81, O_CERTINFO = 172, O_SSL_ENABLE_ALPN = 226, O_SOCKOPTFUNCTION = 20148, O_RESOLVE = 10203, I_LASTSOCKET = 0x200000 + 29, I_CERTINFO = 0x400000 + 34,
    I_TLS_SSL_PTR = 0x400000 + 45, I_ACTIVESOCKET = 0x500000 + 44, E_CURL_AGAIN = 81
};

typedef struct {
    void* h;
    int sock;
} ws_link;

/* struct curl_slist, curl_certinfo and curl_tlssessioninfo, as curl.h lays them out. */
typedef struct curl_line {
    char* text;
    struct curl_line* next;
} curl_line;
typedef struct {
    int count;
    curl_line** certs;
} curl_certs;
typedef struct {
    int backend; /* 1, CURLSSLBACKEND_OPENSSL, for OpenSSL, LibreSSL and BoringSSL */
    void* session;
} curl_tls;

/* The certificate in `pem`, between its BEGIN and END lines, as one of those the server sent. */
static void tls_cert_pem(wsock* w, const char* pem) {
    const char* p = strstr(pem, "-----BEGIN CERTIFICATE-----");
    if (!p) return;
    bytes der = {0};
    cx_u32 bits = 0;
    int n = 0;
    for (p += 27; *p && *p != '-' && *p != '='; p++) {
        char c = *p;
        int v = c >= 'A' && c <= 'Z' ? c - 'A' : c >= 'a' && c <= 'z' ? c - 'a' + 26 : c >= '0' && c <= '9' ? c - '0' + 52 : c == '+' ? 62 : c == '/' ? 63 : -1;
        if (v < 0) continue;
        bits = bits << 6 | (cx_u32)v;
        if ((n = n + 6) >= 8) {
            n -= 8;
            cx_u8 b = (cx_u8)(bits >> n);
            if (!add(&der, &b, 1)) cx_panic_capacity();
        }
    }
    if (der.len) tls_cert(w, der.p, der.len);
    free(der.p);
}

/* What the handshake agreed (CLX-556): the certificates from libcurl, and the version and the
 * cipher from its TLS library where that's OpenSSL or one with its names, found beside libcurl. */
static void tls_facts(wsock* w, void* h) {
    curl_certs* all = NULL;
    if (curl.easy_getinfo(h, I_CERTINFO, &all) == 0 && all) {
        for (int i = 0; i < all->count; i++) {
            for (curl_line* at = all->certs[i]; at; at = at->next) {
                if (at->text && strncmp(at->text, "Cert:", 5) == 0) tls_cert_pem(w, at->text + 5);
            }
        }
    }
    curl_tls* tls = NULL;
    if (curl.easy_getinfo(h, I_TLS_SSL_PTR, &tls) != 0 || !tls || tls->backend != 1 || !tls->session) return;
    int (*version)(const void*);
    const void* (*cipher)(const void*);
    unsigned long (*cipher_id)(const void*);
    *(void**)&version = curl_symbol(curl_lib, "SSL_version");
    *(void**)&cipher = curl_symbol(curl_lib, "SSL_get_current_cipher");
    *(void**)&cipher_id = curl_symbol(curl_lib, "SSL_CIPHER_get_id");
    if (version) w->tls_version = (cx_u32)version(tls->session) & 0xFFFF;
    const void* c = cipher && cipher_id ? cipher(tls->session) : NULL;
    /* Its number is TLS's in the low 16 bits. */
    if (c) w->tls_cipher = (cx_u32)cipher_id(c) & 0xFFFF;
}

/* CURLOPT_OPENSOCKETFUNCTION and CURLOPT_SOCKOPTFUNCTION for TLS over a socket the program gave:
 * libcurl asks for a socket and is given that one, which it closes from then on, and is told it's
 * connected. It gets one only once. */
static int give_socket(void* data, int purpose, curl_sockaddr* a) {
    wsock* w = data;
    (void)purpose, (void)a;
    int fd = (int)w->given;
    w->given = -1;
    return fd;
}
static int is_connected(void* data, int fd, int purpose) {
    (void)data, (void)fd, (void)purpose;
    return 2; /* CURL_SOCKOPT_ALREADY_CONNECTED */
}

static int ws_connect(wsock* w, ws_link* l, cx_u64 deadline, cx_i32* code) {
    (void)deadline; /* libcurl's own timeout is the same */
    l->sock = -1;
    l->h = curl.easy_init();
    if (!l->h) {
        *code = ENOMEM;
        return E_OS;
    }
    void* h = l->h;
    curl.easy_setopt(h, O_NOSIGNAL, 1L);
    curl.easy_setopt(h, O_URL, w->url);
    curl.easy_setopt(h, O_PROXY, "");
    curl.easy_setopt(h, O_HTTP_VERSION, 2L); /* HTTP/1.1, so TLS's ALPN offers nothing else */
    curl.easy_setopt(h, O_PROTOCOLS, 3L);
    curl.easy_setopt(h, O_CONNECT_ONLY, 1L);
    curl.easy_setopt(h, O_TIMEOUT_MS, (long)w->timeout_ms);
    if (w->raw) {
        /* What goes over it needn't be HTTP, so nothing says it is. */
        curl.easy_setopt(h, O_SSL_ENABLE_ALPN, 0L);
        curl.easy_setopt(h, O_CERTINFO, 1L);
        if (w->judge) {
            curl.easy_setopt(h, O_SSL_VERIFYPEER, 0L);
            curl.easy_setopt(h, O_SSL_VERIFYHOST, 0L);
        }
        if (w->trust && !trust_only(h, w->trust, w->trust_len)) {
            CX_PROBED(SYSTEM, curl.easy_cleanup(h));
            return E_UNAVAILABLE;
        }
    }
    curl_slist* known = NULL;
    if (w->given >= 0) {
        curl.easy_setopt(h, O_OPENSOCKETFUNCTION, give_socket);
        curl.easy_setopt(h, O_OPENSOCKETDATA, w);
        curl.easy_setopt(h, O_SOCKOPTFUNCTION, is_connected);
        /* No name is looked up: any address does for one, as nothing connects to it. */
        if (!strchr(w->host, ':')) {
            char line[300];
            snprintf(line, sizeof line, "%s:%u:127.0.0.1", w->host, w->port);
            known = curl.slist_append(NULL, line);
            curl.easy_setopt(h, O_RESOLVE, known);
        }
    }
    int e = CX_PROBED(WAITS, curl.easy_perform(h));
    curl.easy_setopt(h, O_RESOLVE, NULL);
    curl.slist_free_all(known);
    if (e != 0) {
        *code = e;
        CX_PROBED(SYSTEM, curl.easy_cleanup(h));
        return curl_error(e);
    }
    long sock_long = -1;
    int sock = -1;
    if (curl.easy_getinfo(h, I_ACTIVESOCKET, &sock) != 0 || sock < 0) {
        if (curl.easy_getinfo(h, I_LASTSOCKET, &sock_long) == 0) sock = (int)sock_long;
    }
    if (sock < 0) {
        *code = 0;
        CX_PROBED(SYSTEM, curl.easy_cleanup(h));
        return E_OS;
    }
    if (w->raw) tls_facts(w, h);
    if (w->judge && !w->certs.len) {
        /* A TLS library that doesn't show the certificate leaves nothing to judge. */
        CX_PROBED(SYSTEM, curl.easy_cleanup(h));
        *code = 0;
        return E_UNAVAILABLE;
    }
    l->sock = sock;
    return 0;
}

static void ws_disconnect(ws_link* l) { CX_PROBED(SYSTEM, curl.easy_cleanup(l->h)); }

static int ws_send_some(ws_link* l, bytes* out, size_t* at) {
    while (*at < out->len) {
        size_t n = 0;
        int e = CX_PROBED(SYSTEM, curl.easy_send(l->h, out->p + *at, out->len - *at, &n));
        if (e == E_CURL_AGAIN) break;
        if (e != 0) return 0;
        *at += n;
    }
    if (*at == out->len) out->len = 0, *at = 0;
    return 1;
}

static int ws_unsent(ws_link* l) {
    (void)l;
    return 0;
}

static int ws_recv_some(ws_link* l, bytes* in) {
    int got_any = 0;
    for (size_t most = in->len + (1u << 20); in->len < most;) {
        if (!grow(in, 65536)) cx_panic_capacity();
        size_t n = 0;
        int e = CX_PROBED(SYSTEM, curl.easy_recv(l->h, in->p + in->len, 65536, &n));
        if (e == E_CURL_AGAIN) break;
        if (e != 0 || n == 0) return -1;
        in->len += n;
        got_any = 1;
    }
    return got_any;
}

static void ws_poll(wsock* w, ws_link* l, int reading, int writing, cx_u64 deadline) {
    /* A negative descriptor is one poll leaves out. */
    struct pollfd fds[2] = {{reading || writing ? l->sock : -1, (short)((reading ? POLLIN : 0) | (writing ? POLLOUT : 0)), 0}, {w->wake[0], POLLIN, 0}};
    int ms = -1;
    if (deadline != WS_FOREVER) {
        cx_u64 now = ws_now_ms();
        ms = now >= deadline ? 0 : deadline - now > 0x7FFFFFFF ? 0x7FFFFFFF : (int)(deadline - now);
    }
    if (poll(fds, 2, ms) > 0 && (fds[1].revents & POLLIN)) {
        char drain[64];
        while (read(w->wake[0], drain, sizeof drain) > 0) {
        }
    }
}

#else

/* --- WebSockets' connections on Winsock and Schannel ---------------------------------------- */

/* Schannel's calls, from secur32.dll, looked up rather than linked, and the little of sspi.h and
 * schannel.h they need, written out, as mingw-w64's headers lack SCH_CREDENTIALS. */
typedef struct {
    ULONG_PTR lower, upper;
} ws_sec_handle;
typedef struct {
    ULONG size, type;
    void* p;
} ws_sec_buffer;
typedef struct {
    ULONG version, count;
    ws_sec_buffer* buffers;
} ws_sec_desc;
typedef struct {
    ULONG header, trailer, max_message, buffers, block_size;
} ws_stream_sizes;
/* SCH_CREDENTIALS, from Windows 10 1809, which TLS 1.3 needs. */
typedef struct {
    DWORD version, cred_format, creds;
    void* cred_list;
    void* root_store;
    DWORD mappers;
    void* mapper_list;
    DWORD session_lifespan, flags, tls_parameters;
    void* tls_parameter_list;
} ws_sch_credentials;
/* SCHANNEL_CRED, for the Windows before, which stop at TLS 1.2. */
typedef struct {
    DWORD version, creds;
    void* cred_list;
    void* root_store;
    DWORD mappers;
    void* mapper_list;
    DWORD algs;
    void* alg_list;
    DWORD protocols, min_strength, max_strength, session_lifespan, flags, cred_format;
} ws_schannel_cred;

enum {
    SSPI_CRED_OUTBOUND = 2,
    SSPI_SCHANNEL_CRED_VERSION = 4,
    SSPI_SCH_CREDENTIALS_VERSION = 5,
    SSPI_NO_DEFAULT_CREDS = 0x10,
    SSPI_MANUAL_CRED_VALIDATION = 0x8,
    SSPI_AUTO_CRED_VALIDATION = 0x20,
    SSPI_USE_STRONG_CRYPTO = 0x00400000,
    /* ISC_REQ_SEQUENCE_DETECT, _REPLAY_DETECT, _CONFIDENTIALITY, _ALLOCATE_MEMORY, _EXTENDED_ERROR, _STREAM */
    SSPI_WANT = 0x8 | 0x4 | 0x10 | 0x100 | 0x4000 | 0x8000,
    SSPI_EMPTY = 0,
    SSPI_DATA = 1,
    SSPI_TOKEN = 2,
    SSPI_EXTRA = 5,
    SSPI_TRAILER = 6,
    SSPI_HEADER = 7,
    SSPI_ALERT = 17,
    SSPI_STREAM_SIZES = 4,
    SSPI_REMOTE_CERT = 0x53,
    SSPI_CIPHER_INFO = 0x64,
};
/* SecPkgContext_CipherInfo, from Windows Vista. */
typedef struct {
    DWORD version, protocol, suite, base_suite;
    WCHAR suite_name[64], cipher_name[64];
    DWORD cipher_len, block_len;
    WCHAR hash_name[64];
    DWORD hash_len;
    WCHAR exchange_name[64];
    DWORD exchange_min, exchange_max;
    WCHAR cert_name[64];
    DWORD key_type;
} ws_cipher_info;
#define SSPI_OK 0L
#define SSPI_CONTINUE ((LONG)0x00090312L)
#define SSPI_INCOMPLETE ((LONG)0x80090318L)
#define SSPI_INCOMPLETE_CREDENTIALS ((LONG)0x00090320L)
#define SSPI_CONTEXT_EXPIRED ((LONG)0x00090317L)
#define SSPI_RENEGOTIATE ((LONG)0x00090321L)

static struct {
    LONG(WINAPI* acquire)(wchar_t*, wchar_t*, ULONG, void*, void*, void*, void*, ws_sec_handle*, LARGE_INTEGER*);
    LONG(WINAPI* init)(ws_sec_handle*, ws_sec_handle*, wchar_t*, ULONG, ULONG, ULONG, ws_sec_desc*, ULONG, ws_sec_handle*, ws_sec_desc*,
                       ULONG*, LARGE_INTEGER*);
    LONG(WINAPI* delete_context)(ws_sec_handle*);
    LONG(WINAPI* free_cred)(ws_sec_handle*);
    LONG(WINAPI* free_buffer)(void*);
    LONG(WINAPI* query)(ws_sec_handle*, ULONG, void*);
    LONG(WINAPI* encrypt)(ws_sec_handle*, ULONG, ws_sec_desc*, ULONG);
    LONG(WINAPI* decrypt)(ws_sec_handle*, ws_sec_desc*, ULONG, ULONG*);
} sspi;
static int sspi_loaded, wsa_started;
static cx_u32 sspi_state, wsa_state;

static void sspi_load(void) {
    HMODULE m = LoadLibraryW(L"secur32.dll");
    if (!m) return;
    const char* names[8] = {"AcquireCredentialsHandleW", "InitializeSecurityContextW", "DeleteSecurityContext", "FreeCredentialsHandle",
                            "FreeContextBuffer",         "QueryContextAttributesW",    "EncryptMessage",        "DecryptMessage"};
    FARPROC fns[8];
    for (int i = 0; i < 8; i++) {
        fns[i] = GetProcAddress(m, names[i]);
        if (!fns[i]) return;
    }
    memcpy(&sspi.acquire, &fns[0], sizeof(FARPROC));
    memcpy(&sspi.init, &fns[1], sizeof(FARPROC));
    memcpy(&sspi.delete_context, &fns[2], sizeof(FARPROC));
    memcpy(&sspi.free_cred, &fns[3], sizeof(FARPROC));
    memcpy(&sspi.free_buffer, &fns[4], sizeof(FARPROC));
    memcpy(&sspi.query, &fns[5], sizeof(FARPROC));
    memcpy(&sspi.encrypt, &fns[6], sizeof(FARPROC));
    memcpy(&sspi.decrypt, &fns[7], sizeof(FARPROC));
    sspi_loaded = 1;
}

static void wsa_start(void) {
    WSADATA d;
    wsa_started = WSAStartup(MAKEWORD(2, 2), &d) == 0;
}

typedef struct {
    SOCKET s;
    WSAEVENT ev;  /* set when the socket can be read, written after it was full, or closed */
    int blocked;  /* a send found the socket full, and it hasn't said it has room since */
    int tls;
    ws_sec_handle cred, ctx;
    int has_cred, has_ctx;
    wchar_t* target; /* the host, which the certificate must name */
    ws_stream_sizes sizes;
    bytes raw;       /* what came and isn't decrypted yet */
    bytes sealed;    /* what's encrypted and isn't sent yet, from sealed_at */
    size_t sealed_at;
    int renegotiating; /* TLS 1.3 sent a message after the handshake, which Schannel is reading */
} ws_link;

static void ws_poll(wsock* w, ws_link* l, int reading, int writing, cx_u64 deadline) {
    /* The socket's event says once that something has come, until it's read, so one who doesn't
     * read isn't woken for it again and again. */
    (void)reading;
    /* It says it has room only after a send found it full, so a writer that hasn't found it full
     * yet goes and tries. */
    if (writing && !l->blocked) return;
    DWORD ms = INFINITE;
    if (deadline != WS_FOREVER) {
        cx_u64 now = ws_now_ms();
        ms = now >= deadline ? 0 : deadline - now > 0x7FFFFFFF ? 0x7FFFFFFF : (DWORD)(deadline - now);
    }
    HANDLE handles[2] = {l->ev, w->wake};
    WaitForMultipleObjects(2, handles, FALSE, ms);
    WSANETWORKEVENTS happened;
    if (WSAEnumNetworkEvents(l->s, l->ev, &happened) == 0 && (happened.lNetworkEvents & (FD_WRITE | FD_CLOSE))) l->blocked = 0;
}

/* Sends what's sealed, as far as the socket takes it now: 0 if it failed. */
static int ws_flush(ws_link* l) {
    while (l->sealed_at < l->sealed.len) {
        size_t n = l->sealed.len - l->sealed_at;
        int k = send(l->s, l->sealed.p + l->sealed_at, n > (1 << 20) ? (1 << 20) : (int)n, 0);
        if (k > 0) {
            l->sealed_at += (size_t)k;
            continue;
        }
        if (k < 0 && WSAGetLastError() == WSAEWOULDBLOCK) {
            l->blocked = 1;
            break;
        }
        return 0;
    }
    if (l->sealed_at == l->sealed.len) l->sealed.len = 0, l->sealed_at = 0;
    return 1;
}

/* Sends all of `p`, waiting while the socket is full, until `deadline`: 0 if it couldn't. */
static int ws_send_all(wsock* w, ws_link* l, const void* p, size_t n, cx_u64 deadline) {
    if (n && !add(&l->sealed, p, n)) cx_panic_capacity();
    for (;;) {
        if (!ws_flush(l)) return 0;
        if (l->sealed.len == 0) return 1;
        if (ws_now_ms() >= deadline) return 0;
        ws_poll(w, l, 1, 1, deadline);
    }
}

/* Reads what has come onto `raw`, waiting for something until `deadline`: 1 if something came,
 * 0 if the time is up, -1 if the connection ended or failed. */
static int ws_read_raw(wsock* w, ws_link* l, cx_u64 deadline) {
    for (;;) {
        if (!grow(&l->raw, 16384)) cx_panic_capacity();
        int n = recv(l->s, l->raw.p + l->raw.len, 16384, 0);
        if (n > 0) {
            l->raw.len += (size_t)n;
            return 1;
        }
        if (n == 0 || WSAGetLastError() != WSAEWOULDBLOCK) return -1;
        if (ws_now_ms() >= deadline) return 0;
        ws_poll(w, l, 1, 0, deadline);
    }
}

/* What Schannel gave to send, sealed already, onto `sealed`, and the buffers it gave let go. */
static void ws_take_token(ws_link* l, ws_sec_buffer* outb) {
    if (outb[0].p && outb[0].size && !add(&l->sealed, outb[0].p, outb[0].size)) cx_panic_capacity();
    if (outb[0].p) sspi.free_buffer(outb[0].p);
    if (outb[1].p) sspi.free_buffer(outb[1].p);
}

/* What InitializeSecurityContext didn't read of `raw`, kept for the next call or the first
 * records, and what it read dropped. */
static void ws_keep_extra(ws_link* l, ws_sec_buffer* inb) {
    size_t rest = inb[1].type == SSPI_EXTRA ? inb[1].size : 0;
    if (rest > l->raw.len) rest = l->raw.len;
    memmove(l->raw.p, l->raw.p + l->raw.len - rest, rest);
    l->raw.len = rest;
}

/* One step of the handshake, or of reading what TLS 1.3 sends after it, with what's in `raw`. */
static LONG ws_tls_step(ws_link* l, int first) {
    ws_sec_buffer inb[2] = {{(ULONG)l->raw.len, SSPI_TOKEN, l->raw.p}, {0, SSPI_EMPTY, NULL}};
    ws_sec_desc ind = {0, 2, inb};
    ws_sec_buffer outb[2] = {{0, SSPI_TOKEN, NULL}, {0, SSPI_ALERT, NULL}};
    ws_sec_desc outd = {0, 2, outb};
    ULONG got = 0;
    LONG st = CX_PROBED(SYSTEM, sspi.init(&l->cred, first ? NULL : &l->ctx, l->target, SSPI_WANT, 0, 0, first ? NULL : &ind, 0, &l->ctx, &outd, &got, NULL));
    if (first && (st == SSPI_OK || st == SSPI_CONTINUE || st == SSPI_INCOMPLETE_CREDENTIALS)) l->has_ctx = 1;
    ws_take_token(l, outb);
    if (!first && st != SSPI_INCOMPLETE) ws_keep_extra(l, inb);
    return st;
}

/* Whether `cert`, with the others the server sent in its store, chains to one of `w`'s own
 * certificates and is for the host `target`, with nothing else wrong, such as a date: what
 * Schannel checks itself where the system's roots are trusted. */
static int ws_trusted(wsock* w, PCCERT_CONTEXT cert, wchar_t* target) {
    HCERTSTORE roots = NULL;
    HCERTCHAINENGINE engine = NULL;
    PCCERT_CHAIN_CONTEXT chain = NULL;
    int ok = win_own_roots(w->trust, w->trust_len, &roots, &engine) == 0;
    if (ok) {
        chain = win_chain(engine, cert);
        ok = chain && chain->TrustStatus.dwErrorStatus == CERT_TRUST_NO_ERROR;
    }
    if (ok) {
        HTTPSPolicyCallbackData https;
        memset(&https, 0, sizeof https);
        https.cbStruct = sizeof https;
        https.dwAuthType = AUTHTYPE_SERVER;
        https.pwszServerName = target;
        CERT_CHAIN_POLICY_PARA para;
        memset(&para, 0, sizeof para);
        para.cbSize = sizeof para;
        para.pvExtraPolicyPara = &https;
        CERT_CHAIN_POLICY_STATUS status;
        memset(&status, 0, sizeof status);
        status.cbSize = sizeof status;
        ok = c32.verify_policy(CERT_CHAIN_POLICY_SSL, chain, &para, &status) && status.dwError == 0;
    }
    if (chain) c32.free_chain(chain);
    if (engine) c32.free_engine(engine);
    if (roots) c32.close_store(roots, 0);
    return ok;
}

/* What the handshake agreed (CLX-556), once `w`'s own roots, if it has them, trust the server: 0,
 * or E_TLS if they don't. */
static int ws_tls_facts(wsock* w, ws_link* l) {
    once(&c32_state, c32_load);
    PCCERT_CONTEXT cert = NULL;
    if (!c32_loaded || sspi.query(&l->ctx, SSPI_REMOTE_CERT, &cert) != SSPI_OK || !cert) return w->trust || w->judge ? E_TLS : 0;
    if (w->trust && !ws_trusted(w, cert, l->target)) {
        c32.free_cert(cert);
        return E_TLS;
    }
    tls_cert(w, cert->pbCertEncoded, cert->cbCertEncoded);
    /* The others it sent are in the certificate's store, in no order that's said: each is the one
     * that signed the one before it. */
    PCCERT_CONTEXT last = cert;
    for (int depth = 0; depth < 10; depth++) {
        CERT_NAME_BLOB* by = &last->pCertInfo->Issuer;
        PCCERT_CONTEXT at = NULL;
        while ((at = c32.next_cert(cert->hCertStore, at))) {
            CERT_NAME_BLOB* name = &at->pCertInfo->Subject;
            if (name->cbData == by->cbData && memcmp(name->pbData, by->pbData, by->cbData) == 0) break;
        }
        int same = at && at->cbCertEncoded == last->cbCertEncoded && memcmp(at->pbCertEncoded, last->pbCertEncoded, at->cbCertEncoded) == 0;
        if (last != cert) c32.free_cert(last);
        last = cert;
        if (at && !same) {
            tls_cert(w, at->pbCertEncoded, at->cbCertEncoded);
            last = at;
        } else {
            if (at) c32.free_cert(at);
            break;
        }
    }
    if (last != cert) c32.free_cert(last);
    c32.free_cert(cert);
    ws_cipher_info info;
    memset(&info, 0, sizeof info);
    info.version = 1;
    if (sspi.query(&l->ctx, SSPI_CIPHER_INFO, &info) == SSPI_OK) {
        w->tls_version = info.protocol & 0xFFFF;
        w->tls_cipher = info.suite & 0xFFFF;
    }
    return 0;
}

/* The TLS handshake, by `deadline`: 0, or what went wrong. */
static int ws_tls_handshake(wsock* w, ws_link* l, cx_u64 deadline, cx_i32* code) {
    once(&sspi_state, sspi_load);
    if (!sspi_loaded) {
        *code = (cx_i32)GetLastError();
        return E_OS;
    }
    /* With roots of its own, it's ws_tls_facts that checks the server's certificate, before
     * anything is sent over the connection, and where the program judges it, the program does. */
    DWORD checked = w->trust || w->judge ? SSPI_MANUAL_CRED_VALIDATION : SSPI_AUTO_CRED_VALIDATION;
    ws_sch_credentials creds = {0};
    creds.version = SSPI_SCH_CREDENTIALS_VERSION;
    creds.flags = SSPI_NO_DEFAULT_CREDS | checked;
    wchar_t package[] = L"Microsoft Unified Security Protocol Provider";
    LONG st = CX_PROBED(SYSTEM, sspi.acquire(NULL, package, SSPI_CRED_OUTBOUND, NULL, &creds, NULL, NULL, &l->cred, NULL));
    if (st != SSPI_OK) {
        ws_schannel_cred old = {0};
        old.version = SSPI_SCHANNEL_CRED_VERSION;
        old.flags = SSPI_NO_DEFAULT_CREDS | checked | SSPI_USE_STRONG_CRYPTO;
        st = CX_PROBED(SYSTEM, sspi.acquire(NULL, package, SSPI_CRED_OUTBOUND, NULL, &old, NULL, NULL, &l->cred, NULL));
    }
    if (st != SSPI_OK) {
        *code = (cx_i32)st;
        return E_TLS;
    }
    l->has_cred = 1;
    l->target = widen(w->host);
    st = ws_tls_step(l, 1);
    for (;;) {
        if (l->sealed.len && !ws_send_all(w, l, NULL, 0, deadline)) {
            *code = 0;
            return ws_now_ms() >= deadline ? E_TIMEOUT : E_TLS;
        }
        if (st == SSPI_OK) break;
        if (st != SSPI_CONTINUE && st != SSPI_INCOMPLETE && st != SSPI_INCOMPLETE_CREDENTIALS) {
            *code = (cx_i32)st;
            return E_TLS;
        }
        /* With no certificate of its own to give, it goes on without. */
        if (st == SSPI_INCOMPLETE || (st == SSPI_CONTINUE && l->raw.len == 0)) {
            int r = ws_read_raw(w, l, deadline);
            if (r == 0) {
                *code = 0;
                return E_TIMEOUT;
            }
            if (r < 0) {
                *code = (cx_i32)WSAGetLastError();
                return E_TLS;
            }
        }
        st = ws_tls_step(l, 0);
    }
    st = sspi.query(&l->ctx, SSPI_STREAM_SIZES, &l->sizes);
    if (st != SSPI_OK) {
        *code = (cx_i32)st;
        return E_TLS;
    }
    return w->raw ? ws_tls_facts(w, l) : 0;
}

static void ws_disconnect(ws_link* l) {
    if (l->has_ctx) sspi.delete_context(&l->ctx);
    if (l->has_cred) sspi.free_cred(&l->cred);
    if (l->s != INVALID_SOCKET) closesocket(l->s);
    if (l->ev != WSA_INVALID_EVENT) WSACloseEvent(l->ev);
    free(l->target), free(l->raw.p), free(l->sealed.p);
}

/* Waits for a connect started on `s` until `deadline`: 0 once it's made, the WSA error that
 * failed it, or -1 if the time's up. */
static int ws_wait_connect(SOCKET s, cx_u64 deadline) {
    cx_u64 now = ws_now_ms();
    if (now >= deadline) return -1;
    cx_u64 ms = deadline - now;
    if (ms > 0x7FFFFFFF) ms = 0x7FFFFFFF;
    fd_set wr, ex;
    FD_ZERO(&wr);
    FD_ZERO(&ex);
    FD_SET(s, &wr);
    FD_SET(s, &ex);
    struct timeval tv = {(long)(ms / 1000), (long)(ms % 1000) * 1000};
    int n = select(0, NULL, &wr, &ex, &tv);
    if (n == 0) return -1;
    if (n < 0) return WSAGetLastError();
    int err = 0, len = sizeof err;
    if (getsockopt(s, SOL_SOCKET, SO_ERROR, (char*)&err, &len) != 0) return WSAGetLastError();
    return FD_ISSET(s, &ex) && !err ? WSAECONNREFUSED : err;
}

/* The rest once the socket is connected: its event, and the TLS handshake over it. The socket is
 * closed if that fails. */
static int ws_connected(wsock* w, ws_link* l, cx_u64 deadline, cx_i32* code) {
    *code = 0;
    BOOL nodelay = TRUE;
    setsockopt(l->s, IPPROTO_TCP, TCP_NODELAY, (const char*)&nodelay, sizeof nodelay);
    l->ev = WSACreateEvent();
    if (l->ev == WSA_INVALID_EVENT || WSAEventSelect(l->s, l->ev, FD_READ | FD_WRITE | FD_CLOSE) != 0) {
        *code = (cx_i32)WSAGetLastError();
        ws_disconnect(l);
        return E_OS;
    }
    int e = l->tls ? ws_tls_handshake(w, l, deadline, code) : 0;
    if (e) ws_disconnect(l);
    return e;
}

static int ws_connect(wsock* w, ws_link* l, cx_u64 deadline, cx_i32* code) {
    memset(l, 0, sizeof *l);
    l->s = INVALID_SOCKET;
    l->ev = WSA_INVALID_EVENT;
    l->tls = w->tls;
    once(&wsa_state, wsa_start);
    if (!wsa_started) {
        *code = (cx_i32)WSAGetLastError();
        return E_OS;
    }
    if (w->given >= 0) {
        /* Connected already, and closed by `ws_disconnect` from here on. */
        l->s = (SOCKET)w->given;
        w->given = -1;
        u_long on = 1;
        ioctlsocket(l->s, FIONBIO, &on);
        return ws_connected(w, l, deadline, code);
    }
    char port[8];
    ws_port_text(w->port, port);
    struct addrinfo hints = {0}, *found = NULL;
    hints.ai_family = AF_UNSPEC;
    hints.ai_socktype = SOCK_STREAM;
    hints.ai_protocol = IPPROTO_TCP;
    int e = getaddrinfo(w->host, port, &hints, &found);
    if (e != 0) {
        *code = e;
        return E_RESOLVE;
    }
    /* Each of the host's addresses in turn, until one answers or the time's up. */
    int failed = E_CONNECT;
    for (struct addrinfo* a = found; a && l->s == INVALID_SOCKET; a = a->ai_next) {
        SOCKET s = socket(a->ai_family, a->ai_socktype, a->ai_protocol);
        if (s == INVALID_SOCKET) {
            *code = WSAGetLastError();
            continue;
        }
        u_long on = 1;
        ioctlsocket(s, FIONBIO, &on);
        int r = connect(s, a->ai_addr, (int)a->ai_addrlen) == 0 ? 0 : WSAGetLastError();
        if (r == WSAEWOULDBLOCK) r = ws_wait_connect(s, deadline);
        if (r == 0) {
            l->s = s;
            break;
        }
        closesocket(s);
        if (r < 0) {
            failed = E_TIMEOUT, *code = 0;
            break;
        }
        *code = r;
    }
    freeaddrinfo(found);
    if (l->s == INVALID_SOCKET) return failed;
    return ws_connected(w, l, deadline, code);
}

static int ws_send_some(ws_link* l, bytes* out, size_t* at) {
    if (!l->tls) {
        while (*at < out->len) {
            size_t n = out->len - *at;
            int k = send(l->s, out->p + *at, n > (1 << 20) ? (1 << 20) : (int)n, 0);
            if (k > 0) {
                *at += (size_t)k;
                continue;
            }
            if (k < 0 && WSAGetLastError() == WSAEWOULDBLOCK) {
                l->blocked = 1;
                break;
            }
            return 0;
        }
        if (*at == out->len) out->len = 0, *at = 0;
        return 1;
    }
    /* Sealed into TLS records, at most the largest Schannel makes each, to go as the socket takes
     * them. */
    while (*at < out->len) {
        size_t n = out->len - *at;
        if (n > l->sizes.max_message) n = l->sizes.max_message;
        if (!grow(&l->sealed, l->sizes.header + n + l->sizes.trailer)) cx_panic_capacity();
        char* rec = l->sealed.p + l->sealed.len;
        memcpy(rec + l->sizes.header, out->p + *at, n);
        ws_sec_buffer b[4] = {{l->sizes.header, SSPI_HEADER, rec},
                              {(ULONG)n, SSPI_DATA, rec + l->sizes.header},
                              {l->sizes.trailer, SSPI_TRAILER, rec + l->sizes.header + n},
                              {0, SSPI_EMPTY, NULL}};
        ws_sec_desc d = {0, 4, b};
        if (sspi.encrypt(&l->ctx, 0, &d, 0) != SSPI_OK) return 0;
        l->sealed.len += (size_t)b[0].size + b[1].size + b[2].size;
        *at += n;
    }
    out->len = 0, *at = 0;
    return ws_flush(l);
}

static int ws_unsent(ws_link* l) { return l->sealed.len > l->sealed_at; }

/* Decrypts the whole records in `raw` onto `in`: 1 if anything came, 0 if nothing did, -1 if the
 * server ended the TLS session or it failed. */
static int ws_unseal(ws_link* l, bytes* in) {
    int got = 0;
    for (;;) {
        if (l->renegotiating) {
            LONG st = ws_tls_step(l, 0);
            if (st == SSPI_INCOMPLETE) break;
            if (st != SSPI_OK && st != SSPI_CONTINUE) return -1;
            l->renegotiating = st == SSPI_CONTINUE;
            if (l->raw.len == 0) break;
            continue;
        }
        if (l->raw.len == 0) break;
        ws_sec_buffer b[4] = {{(ULONG)l->raw.len, SSPI_DATA, l->raw.p}, {0, SSPI_EMPTY, NULL}, {0, SSPI_EMPTY, NULL}, {0, SSPI_EMPTY, NULL}};
        ws_sec_desc d = {0, 4, b};
        LONG st = sspi.decrypt(&l->ctx, &d, 0, NULL);
        if (st == SSPI_INCOMPLETE) break;
        if (st != SSPI_OK && st != SSPI_RENEGOTIATE && st != SSPI_CONTEXT_EXPIRED) return -1;
        /* The server has ended the TLS session. That record is left as it came, encrypted, in the
         * first buffer, so there are no bytes of the server's in it. */
        if (st == SSPI_CONTEXT_EXPIRED) return -1;
        /* What came is in one of the others: the first has the record's header now. */
        size_t rest = 0;
        for (int i = 1; i < 4; i++) {
            if (b[i].type == SSPI_DATA && b[i].size) {
                if (!add(in, b[i].p, b[i].size)) cx_panic_capacity();
                got = 1;
            } else if (b[i].type == SSPI_EXTRA) {
                rest = b[i].size;
            }
        }
        if (rest > l->raw.len) rest = l->raw.len;
        memmove(l->raw.p, l->raw.p + l->raw.len - rest, rest);
        l->raw.len = rest;
        /* TLS 1.3's messages after the handshake, as a new session ticket or a key update, go
         * back to InitializeSecurityContext. */
        if (st == SSPI_RENEGOTIATE) l->renegotiating = 1;
    }
    return got;
}

static int ws_recv_some(ws_link* l, bytes* in) {
    int got_any = 0, ended = 0;
    bytes* to = l->tls ? &l->raw : in;
    for (size_t most = to->len + (1u << 20); to->len < most;) {
        if (!grow(to, 65536)) cx_panic_capacity();
        int n = recv(l->s, to->p + to->len, 65536, 0);
        if (n > 0) {
            to->len += (size_t)n;
            got_any = 1;
            continue;
        }
        if (n == 0 || WSAGetLastError() != WSAEWOULDBLOCK) ended = 1;
        break;
    }
    if (l->tls) {
        got_any = 0;
        int r = ws_unseal(l, in);
        if (r > 0) got_any = 1;
        if (r < 0) ended = 1;
    }
    return ended ? -1 : got_any;
}

#endif

/* Makes the handshake over the connection `l`, by `deadline`, then reads and writes frames until
 * the connection ends. */
static void ws_talk(wsock* w, ws_link* l, cx_u64 deadline) {
    bytes out = {0}, in = {0}, message = {0};
    cx_u8 nonce[16];
    ws_random(nonce, sizeof nonce);
    char key[25];
    ws_base64(nonce, sizeof nonce, key);
    int bracket = strchr(w->host, ':') != NULL;
    char port[9] = "";
    if (w->port != (w->tls ? 443u : 80u)) {
        port[0] = ':';
        ws_port_text(w->port, port + 1);
    }
    const char* parts[] = {"GET ", w->target, " HTTP/1.1\r\nHost: ", bracket ? "[" : "", w->host, bracket ? "]" : "", port,
                           "\r\nUpgrade: websocket\r\nConnection: Upgrade\r\nSec-WebSocket-Key: ", key,
                           "\r\nSec-WebSocket-Version: 13\r\n", has_header(w->head, "user-agent") ? "" : "User-Agent: Calx\r\n",
                           w->head, "\r\n"};
    for (size_t i = 0; i < sizeof parts / sizeof parts[0]; i++) {
        if (!add(&out, parts[i], strlen(parts[i]))) cx_panic_capacity();
    }
    size_t sent = 0, head_end = 0, scanned = 0;
    int failed = 0;
    for (;;) {
        if (!ws_send_some(l, &out, &sent)) {
            failed = E_PROTOCOL;
            break;
        }
        int r = ws_recv_some(l, &in);
        /* The head ends at its blank line, which may have come with the server's close, as a
         * refusal's does. */
        for (size_t i = scanned; i + 3 < in.len; i++) {
            if (memcmp(in.p + i, "\r\n\r\n", 4) == 0) {
                head_end = i + 4;
                break;
            }
        }
        if (head_end) break;
        scanned = in.len > 3 ? in.len - 3 : 0;
        if (r < 0) {
            failed = E_PROTOCOL;
            break;
        }
        if (in.len > 65536) {
            failed = E_PROTOCOL;
            break;
        }
        if (ws_now_ms() >= deadline) {
            failed = E_TIMEOUT;
            break;
        }
        if (r == 0) ws_poll(w, l, 1, out.len > 0 || ws_unsent(l), deadline);
    }
    if (!failed) {
        /* "HTTP/1.1 101 Switching Protocols", the upgrade, and the key's answer. */
        const char* head = in.p;
        unsigned status = 0;
        size_t i = 0;
        while (i < head_end && head[i] != ' ') i++;
        while (i < head_end && head[i] == ' ') i++;
        for (int d = 0; d < 3 && i < head_end && head[i] >= '0' && head[i] <= '9'; d++) status = status * 10 + (unsigned)(head[i++] - '0');
        if (head_end < 5 || memcmp(head, "HTTP/", 5) != 0 || status < 100) {
            failed = E_PROTOCOL;
        } else if (status != 101) {
            ws_lock(w);
            w->status = status;
            ws_unlock(w);
            failed = E_REFUSED;
        } else {
            char accept[64];
            memcpy(accept, key, 24);
            memcpy(accept + 24, "258EAFA5-E914-47DA-95CA-C5AB0DC85B11", 36);
            cx_u8 digest[20];
            ws_sha1((const cx_u8*)accept, 60, digest);
            char want[29];
            ws_base64(digest, 20, want);
            size_t ul = 0, cl = 0, al = 0, xl = 0, pl = 0;
            const char* up = ws_header(head, head_end, "upgrade", &ul);
            const char* conn = ws_header(head, head_end, "connection", &cl);
            const char* acc = ws_header(head, head_end, "sec-websocket-accept", &al);
            const char* ext = ws_header(head, head_end, "sec-websocket-extensions", &xl);
            const char* proto = ws_header(head, head_end, "sec-websocket-protocol", &pl);
            if (!up || !ws_has_token(up, ul, "websocket") || !conn || !ws_has_token(conn, cl, "upgrade") || !acc || al != 28 ||
                memcmp(acc, want, 28) != 0 || (ext && xl)) {
                failed = E_PROTOCOL;
            } else {
                ws_lock(w);
                if (proto && pl && !add(&w->protocol, proto, pl)) cx_panic_capacity_held();
                if (w->state == WS_CONNECTING) w->state = WS_OPEN;
                w->heard_ms = ws_now_ms();
                ws_signal(w);
                ws_tell(w);
                ws_unlock(w);
            }
        }
    }
    if (failed) {
        ws_fail(w, failed, 0);
        free(out.p), free(in.p);
        return;
    }
    /* What came after the handshake's head is the first frames. */
    memmove(in.p, in.p + head_end, in.len - head_end);
    in.len -= head_end;

    /* Frames, until the connection ends. `fragment` is the opcode of the message whose frames are
     * coming, or 0. The keepalive: when anything last came from the server, how many reads have
     * brought something, and, while a ping waits, when it went and that count then. */
    int fragment = 0, close_sent = 0, close_got = 0;
    cx_u64 close_by = WS_FOREVER;
    cx_u64 heard = ws_now_ms(), reads = 0, pinged = 0, pinged_reads = 0;
    cx_u32 pings = 0;
    size_t taken_in = 0;
    bytes queued = {0};
    for (;;) {
        /* The program's messages and its close, made into frames. */
        ws_lock(w);
        if (w->out.len) {
            bytes t = queued;
            queued = w->out;
            w->out = t;
            w->out.len = 0;
        }
        int closing = w->closing;
        cx_u32 my_code = w->my_code;
        ws_unlock(w);
        for (size_t i = 0; i + 9 <= queued.len;) {
            int op = (cx_u8)queued.p[i];
            cx_u64 n = 0;
            for (int k = 0; k < 8; k++) n = n << 8 | (cx_u8)queued.p[i + 1 + k];
            if (!close_sent) ws_frame(&out, op, (const cx_u8*)queued.p + i + 9, (size_t)n);
            i += 9 + (size_t)n;
        }
        queued.len = 0;
        if (closing && !close_sent) {
            ws_lock(w);
            ws_close_frame(&out, my_code, (const cx_u8*)w->my_reason.p, w->my_reason.len);
            ws_unlock(w);
            close_sent = 1;
            cx_u64 wait = w->timeout_ms < 10000 ? w->timeout_ms : 10000;
            close_by = ws_now_ms() + wait;
        }
        if (!ws_send_some(l, &out, &sent)) {
            ws_end(w, E_CLOSED, CLOSE_ABNORMAL, NULL, 0);
            break;
        }
        if (close_got && out.len == 0 && !ws_unsent(l)) break;
        size_t before = in.len;
        int r = ws_recv_some(l, &in);
        if (in.len > before) {
            heard = ws_now_ms();
            reads++;
            ws_lock(w);
            w->heard_ms = heard;
            ws_unlock(w);
        }
        /* Each whole frame that has come. */
        int fail_code = 0, fail_error = 0;
        while (!fail_code && !close_got) {
            size_t avail = in.len - taken_in;
            const cx_u8* p = (const cx_u8*)in.p + taken_in;
            if (avail < 2) break;
            int fin = p[0] & 0x80, rsv = p[0] & 0x70, op = p[0] & 0x0F, masked = p[1] & 0x80;
            cx_u64 n = p[1] & 0x7F;
            size_t at = 2;
            if (n == 126) {
                if (avail < 4) break;
                n = (cx_u64)p[2] << 8 | p[3], at = 4;
            } else if (n == 127) {
                if (avail < 10) break;
                n = 0;
                for (int k = 0; k < 8; k++) n = n << 8 | p[2 + k];
                at = 10;
            }
            int control = op & 8;
            if (rsv || masked || (n >> 63) || (control && (!fin || n > 125)) || (op > OP_BINARY && op < OP_CLOSE) || op > OP_PONG ||
                (op == OP_CONTINUE && !fragment) || ((op == OP_TEXT || op == OP_BINARY) && fragment)) {
                fail_code = CLOSE_PROTOCOL, fail_error = E_PROTOCOL;
                break;
            }
            if (!control && message.len + n > w->limit) {
                fail_code = CLOSE_TOO_BIG, fail_error = E_TOO_LONG;
                break;
            }
            if (avail - at < n) break;
            const cx_u8* body = p + at;
            taken_in += at + (size_t)n;
            if (op == OP_PING) {
                if (!close_sent) ws_frame(&out, OP_PONG, body, (size_t)n);
            } else if (op == OP_PONG) {
            } else if (op == OP_CLOSE) {
                cx_u32 code = CLOSE_NO_STATUS;
                if (n == 1) {
                    fail_code = CLOSE_PROTOCOL, fail_error = E_PROTOCOL;
                    break;
                }
                if (n >= 2) {
                    code = (cx_u32)body[0] << 8 | body[1];
                    if (!ws_close_code_ok(code)) {
                        fail_code = CLOSE_PROTOCOL, fail_error = E_PROTOCOL;
                        break;
                    }
                    if (!ws_utf8(body + 2, (size_t)n - 2)) {
                        fail_code = CLOSE_NOT_UTF8, fail_error = E_PROTOCOL;
                        break;
                    }
                }
                if (!close_sent) {
                    ws_close_frame(&out, code, NULL, 0);
                    close_sent = 1;
                }
                close_got = 1;
                ws_end(w, E_CLOSED, code, n > 2 ? body + 2 : NULL, n > 2 ? (size_t)n - 2 : 0);
            } else {
                if (op != OP_CONTINUE) fragment = op;
                if (!add(&message, body, (size_t)n)) cx_panic_capacity();
                if (fin) {
                    if (fragment == OP_TEXT && !ws_utf8((const cx_u8*)message.p, message.len)) {
                        fail_code = CLOSE_NOT_UTF8, fail_error = E_PROTOCOL;
                        break;
                    }
                    if (!close_sent) ws_deliver(w, fragment, (const cx_u8*)message.p, message.len);
                    message.len = 0;
                    fragment = 0;
                }
            }
        }
        if (taken_in > 0 && (taken_in == in.len || taken_in > 1 << 20)) {
            memmove(in.p, in.p + taken_in, in.len - taken_in);
            in.len -= taken_in;
            taken_in = 0;
        }
        if (fail_code) {
            /* Close with the code that says why, as far as the connection takes it now. */
            if (!close_sent) {
                ws_close_frame(&out, (cx_u32)fail_code, NULL, 0);
                ws_send_some(l, &out, &sent);
            }
            ws_fail(w, fail_error, 0);
            break;
        }
        if (close_got) {
            /* The answer to the server's close goes out, for a while at most, then it's done. */
            if (close_by == WS_FOREVER) close_by = ws_now_ms() + (w->timeout_ms < 10000 ? w->timeout_ms : 10000);
            if (ws_now_ms() >= close_by) break;
            /* What the frames above added goes now, as Network.framework's poll waits for news, not
             * for room to write. */
            if (out.len && !ws_send_some(l, &out, &sent)) continue;
            if (out.len || ws_unsent(l)) ws_poll(w, l, 1, 1, close_by);
            continue;
        }
        if (r < 0) {
            ws_end(w, E_CLOSED, CLOSE_ABNORMAL, NULL, 0);
            break;
        }
        if (close_sent && ws_now_ms() >= close_by) {
            ws_fail(w, E_TIMEOUT, 0);
            break;
        }
        /* The keepalive: a ping once nothing has come for the interval, and the end if nothing
         * comes for the timeout after it. Anything that comes answers it, not just its pong, as a
         * pong may wait behind a long message. */
        cx_u64 wake_at = close_by;
        if (w->ping_interval_ms && !close_sent) {
            cx_u64 now = ws_now_ms();
            if (pinged && reads != pinged_reads) pinged = 0;
            if (!pinged) {
                cx_u64 due = heard + w->ping_interval_ms;
                if (now >= due) {
                    pings++;
                    cx_u8 body[4] = {(cx_u8)(pings >> 24), (cx_u8)(pings >> 16), (cx_u8)(pings >> 8), (cx_u8)pings};
                    ws_frame(&out, OP_PING, body, 4);
                    pinged = now, pinged_reads = reads;
                    continue;
                }
                if (due < wake_at) wake_at = due;
            } else {
                cx_u64 dead = pinged + w->ping_timeout_ms;
                if (now >= dead) {
                    /* Gone quiet: told so, as far as the connection takes it now, and let go. */
                    static const char why[] = "keepalive ping timeout";
                    ws_close_frame(&out, CLOSE_SERVER_ERROR, (const cx_u8*)why, sizeof why - 1);
                    ws_send_some(l, &out, &sent);
                    ws_fail(w, E_TIMEOUT, 0);
                    break;
                }
                if (dead < wake_at) wake_at = dead;
            }
        }
        if (r == 0) {
            /* A pong the frames above added goes before the wait, as in the close's case. */
            if (out.len && !ws_send_some(l, &out, &sent)) continue;
            ws_poll(w, l, 1, out.len > 0 || ws_unsent(l), wake_at);
        }
    }
    free(out.p), free(in.p), free(message.p), free(queued.p);
}

/* The most a TLS connection (CLX-556) reads ahead of the program: past it the server's bytes wait
 * in the network, and then at the server, until the program takes some. */
#define RAW_MOST ((size_t)1 << 20)

/* Reads and writes a TLS connection's bytes as they are, until it ends (CLX-556). */
static void raw_talk(wsock* w, ws_link* l, cx_u64 deadline) {
    bytes out = {0}, in = {0};
    size_t sent = 0;
    cx_u64 close_by = WS_FOREVER;
    ws_lock(w);
    if (w->judge) {
        /* Its program says yes, closes it, or runs out of the time it gave the whole opening. */
        w->asking = 1;
        ws_signal(w);
        ws_tell(w);
        while (w->asking == 1 && !w->closing && ws_sleep(w, deadline)) {
        }
        if (w->asking != 2) {
            ws_end_locked(w, w->closing ? E_CLOSED : E_TIMEOUT, 0, NULL, 0);
            ws_unlock(w);
            return;
        }
    }
    if (w->state == WS_CONNECTING) w->state = WS_OPEN;
    ws_signal(w);
    ws_tell(w);
    ws_unlock(w);
    for (;;) {
        ws_lock(w);
        if (w->out.len && out.len == 0) {
            bytes t = out;
            out = w->out;
            w->out = t;
        } else if (w->out.len) {
            if (!add(&out, w->out.p, w->out.len)) cx_panic_capacity_held();
            w->out.len = 0;
        }
        int closing = w->closing, full = w->held >= RAW_MOST;
        ws_unlock(w);
        /* What the server sent before a connection failed is still the program's. */
        int lost = !ws_send_some(l, &out, &sent);
        if (sent > RAW_MOST) {
            memmove(out.p, out.p + sent, out.len - sent);
            out.len -= sent, sent = 0;
        }
        int writing = !lost && (out.len > 0 || ws_unsent(l));
        ws_lock(w);
        w->sending = lost ? 0 : out.len - sent;
        ws_unlock(w);
        if (closing) {
            /* What the program sent goes, for a while at most, and the server isn't heard any more. */
            if (close_by == WS_FOREVER) close_by = ws_now_ms() + (w->timeout_ms < 10000 ? w->timeout_ms : 10000);
            if (!writing || ws_now_ms() >= close_by) break;
            ws_poll(w, l, 0, 1, close_by);
            continue;
        }
        if (full && !lost) {
            ws_poll(w, l, 0, writing, WS_FOREVER);
            continue;
        }
        int r = ws_recv_some(l, &in);
        if (in.len) ws_deliver(w, OP_BINARY, (const cx_u8*)in.p, in.len);
        in.len = 0;
        if (r < 0 || (r == 0 && lost)) break;
        if (r == 0) ws_poll(w, l, 1, writing, WS_FOREVER);
    }
    ws_end(w, E_CLOSED, 0, NULL, 0);
    free(out.p), free(in.p);
}

/* Connects, makes the handshake, then reads and writes frames until the connection ends. */
static void ws_run(wsock* w) {
    cx_u64 deadline = ws_now_ms() + w->timeout_ms;
    ws_link link;
    cx_i32 code = 0;
    int e = ws_early(w, &code);
    if (!e) e = ws_connect(w, &link, deadline, &code);
    if (e) {
        ws_drop_given(w);
        ws_fail(w, e, code);
        return;
    }
    if (w->raw) raw_talk(w, &link, deadline);
    else ws_talk(w, &link, deadline);
    ws_disconnect(&link);
}

#ifdef _WIN32
static DWORD WINAPI ws_thread_main(LPVOID p) {
    ws_run(p);
    return 0;
}
#else
static void* ws_thread_main(void* p) {
    ws_run(p);
    return NULL;
}
#endif

/* A connection that hasn't started, which may take `timeout_ms` to open. */
static wsock* ws_new(cx_u32 timeout_ms) {
    wsock* w = calloc(1, sizeof(wsock));
    if (!w) cx_panic_capacity();
    ws_init_lock(w);
    w->timeout_ms = timeout_ms;
    w->state = WS_CONNECTING;
    w->given = -1;
#ifndef _WIN32
    w->wake[0] = w->wake[1] = -1;
#endif
    return w;
}

/* Starts the thread of a connection to what `r` was read from, unless there was an error, which
 * it then ends with. */
static cx_u64 ws_begin(wsock* w, const request* r, int error) {
    w->url = r->url, w->host = r->host, w->target = r->target, w->port = r->port, w->tls = r->https;
#ifdef _WIN32
    if (!error) {
        w->wake = CreateEventW(NULL, FALSE, FALSE, NULL);
        if (!w->wake) error = E_OS, w->code = (cx_i32)GetLastError();
    }
#else
#ifndef CX_IOS
    if (!error) {
        once(&curl_state, curl_load);
        if (!curl_loaded || !curl.easy_send || !curl.easy_recv || (w->trust && !curl_blobs)) error = E_UNAVAILABLE;
    }
#endif
    if (!error) {
        if (pipe(w->wake) != 0) {
            error = E_OS, w->code = errno;
            w->wake[0] = w->wake[1] = -1;
        } else {
            for (int i = 0; i < 2; i++) {
                fcntl(w->wake[i], F_SETFD, FD_CLOEXEC);
                fcntl(w->wake[i], F_SETFL, fcntl(w->wake[i], F_GETFL) | O_NONBLOCK);
            }
        }
    }
#endif
    if (!error) {
        int e = cx_os_thread(&w->thread, ws_thread_main, w);
        if (e == 0) w->started = 1;
        else error = E_OS, w->code = (cx_i32)e;
    }
    if (error) {
        w->state = WS_CLOSED;
        w->error = error;
    }
    return table_add(&sockets, w);
}

/* Starts connecting to `url`, `ws://` or `wss://`, with the caller's header lines, each ending in
 * "\r\n", which std.http.websocket has checked. The connection may take `timeout_ms` to open, a
 * message may be `limit` bytes long, and with a ping interval it's pinged when it's been quiet
 * that long, and ends if it stays quiet for the ping timeout after. */
cx_u64 cx_http_ws_open(const cx_u8* url, cx_usize url_len, const cx_u8* head, cx_usize head_len, cx_u32 timeout_ms, cx_usize limit,
                       cx_u32 ping_interval_ms, cx_u32 ping_timeout_ms) {
    wsock* w = ws_new(timeout_ms);
    w->limit = limit;
    w->ping_interval_ms = ping_interval_ms;
    w->ping_timeout_ms = ping_timeout_ms;
    w->head = dup_text((const char*)head, head_len);
    /* ws:// is http:// and wss:// is https:// to std.http's URL reader. */
    request r = {0};
    int ok = 0;
    if (url_len >= 6 && starts_ci((const char*)url, url_len, "wss://")) {
        char* u = malloc(url_len + 3);
        if (!u) cx_panic_capacity();
        memcpy(u, "https://", 8);
        memcpy(u + 8, url + 6, url_len - 6);
        ok = parse_url(&r, u, url_len + 2);
        free(u);
    } else if (url_len >= 5 && starts_ci((const char*)url, url_len, "ws://")) {
        char* u = malloc(url_len + 3);
        if (!u) cx_panic_capacity();
        memcpy(u, "http://", 7);
        memcpy(u + 7, url + 5, url_len - 5);
        ok = parse_url(&r, u, url_len + 2);
        free(u);
    }
    return ws_begin(w, &r, ok ? 0 : E_BAD_URL);
}

static wsock* ws_of(cx_u64 h) { return table_find(&sockets, h); }

/* Wakes the connection's thread to send what's queued. */
static void ws_wake(wsock* w) {
#ifdef _WIN32
    if (w->wake) SetEvent(w->wake);
#else
    char b = 1;
    ssize_t n = write(w->wake[1], &b, 1);
    (void)n;
#endif
}

/* 0 while it's connecting, 1 once it's open, 2 once it's closed, and -1 if it was let go. */
cx_i32 cx_http_ws_state(cx_u64 h) {
    wsock* w = ws_of(h);
    if (!w) return -1;
    ws_lock(w);
    int s = w->state;
    ws_unlock(w);
    return s;
}

/* Waits while it's connecting, and gives what went wrong, 0 if it's open. */
cx_i32 cx_http_ws_wait_open(cx_u64 h) {
    wsock* w = ws_of(h);
    if (!w) return -1;
    ws_lock(w);
    while (w->state == WS_CONNECTING) ws_sleep(w, WS_FOREVER);
    int e = w->state == WS_OPEN ? 0 : w->error;
    ws_unlock(w);
    return e;
}

/* The milliseconds since anything last came from the server, or since it opened: 0 while it's
 * opening, or if it never opened. */
cx_u64 cx_http_ws_idle_ms(cx_u64 h) {
    wsock* w = ws_of(h);
    if (!w) return 0;
    ws_lock(w);
    cx_u64 heard = w->heard_ms;
    ws_unlock(w);
    if (!heard) return 0;
    cx_u64 now = ws_now_ms();
    return now > heard ? now - heard : 0;
}

/* Sends a message, OP_TEXT or OP_BINARY, or queues it while the connection opens: 0, or what the
 * connection ended with. */
cx_i32 cx_http_ws_send(cx_u64 h, cx_u32 op, const cx_u8* p, cx_usize n) {
    wsock* w = ws_of(h);
    if (!w) return -1;
    ws_lock(w);
    int state = w->state, error = w->error;
    if (state == WS_CLOSED || w->closing) {
        ws_unlock(w);
        return state == WS_CLOSED ? error : E_CLOSED;
    }
    cx_u8 rec[9];
    rec[0] = (cx_u8)op;
    for (int k = 0; k < 8; k++) rec[1 + k] = (cx_u8)((cx_u64)n >> (56 - 8 * k));
    if (!add(&w->out, rec, 9) || (n && !add(&w->out, p, n))) cx_panic_capacity_held();
    ws_unlock(w);
    ws_wake(w);
    return 0;
}

/* Takes the next message, waiting up to `timeout_ms` for one: its opcode, with its bytes for
 * cx_http_ws_taken; 0 if none came in the time; or, once the connection has ended and every
 * message before the end is taken, what it ended with, as a negative number. */
cx_i32 cx_http_ws_receive(cx_u64 h, cx_u32 timeout_ms) {
    wsock* w = ws_of(h);
    if (!w) return -1000;
    cx_u64 deadline = ws_now_ms() + timeout_ms;
    ws_lock(w);
    for (;;) {
        if (w->first) {
            ws_message* m = w->first;
            w->first = m->next;
            if (!w->first) w->last = NULL;
            w->taken.len = 0;
            if (m->len && !add(&w->taken, m->data, m->len)) cx_panic_capacity_held();
            int kind = m->kind;
            /* A TLS connection's thread that stopped reading, as the program was far behind, goes on. */
            int more = w->raw && w->held >= RAW_MOST && w->held - m->len < RAW_MOST;
            w->held -= m->len;
            free(m);
            ws_unlock(w);
            if (more) ws_wake(w);
            return kind;
        }
        if (w->state == WS_CLOSED) {
            int e = w->error;
            ws_unlock(w);
            return -e;
        }
        if (w->woken) {
            w->woken = 0;
            break;
        }
        if (!ws_sleep(w, deadline)) break;
    }
    ws_unlock(w);
    return 0;
}

/* Wakes the receive waiting on the connection, or the next one, from any thread: it gives 0 once
 * no message is queued. The table's lock is held throughout, so a close on another thread, which
 * takes the connection out of the table before freeing it, waits for this to finish, and a wake
 * after it finds nothing (CLX-437). */
void cx_http_ws_wake(cx_u64 h) {
    cx_u32 i = (cx_u32)h - 1, gen = (cx_u32)(h >> 32);
    lock();
    wsock* w = i < sockets.count && sockets.slots[i].gen == gen ? (wsock*)sockets.slots[i].p : NULL;
    if (w) {
        ws_lock(w);
        w->woken = 1;
        ws_signal(w);
        ws_unlock(w);
    }
    unlock();
}

/* Has the connection's thread wake the poller `net` each time it queues a message, and as the
 * connection opens and ends (CLX-440): at once, too, if a message is queued or it has ended, so
 * what came before is heard. Under `mu`, as the thread's wakes are, so none is missed. */
void cx_http_ws_wake_on(cx_u64 h, cx_usize hooks, cx_u64 net) {
    wsock* w = ws_of(h);
    if (!w) return;
    ws_lock(w);
    w->wake_hooks = hooks;
    w->wake_net = net;
    if (w->first || w->state == WS_CLOSED) ws_tell(w);
    ws_unlock(w);
}

cx_usize cx_http_ws_taken_len(cx_u64 h) { return ws_of(h)->taken.len; }

void cx_http_ws_taken(cx_u64 h, cx_u8* out) {
    wsock* w = ws_of(h);
    if (w->taken.len) memcpy(out, w->taken.p, w->taken.len);
    w->taken.len = 0;
}

/* What the connection ended with, beyond its kind: the system's code for E_OS, the handshake's
 * status for E_REFUSED, and the close's code for E_CLOSED. */
cx_i32 cx_http_ws_code(cx_u64 h) {
    wsock* w = ws_of(h);
    ws_lock(w);
    cx_i32 c = w->error == E_REFUSED ? (cx_i32)w->status : w->error == E_CLOSED ? (cx_i32)w->close_code : w->code;
    ws_unlock(w);
    return c;
}

/* The close's reason for 0, the protocol the server chose for 1, or the certificates it sent for
 * 2, each in DER after its length in 3 bytes. */
static bytes* ws_text_of(wsock* w, cx_u32 which) { return which == 0 ? &w->close_reason : which == 1 ? &w->protocol : &w->certs; }

cx_usize cx_http_ws_text_len(cx_u64 h, cx_u32 which) {
    wsock* w = ws_of(h);
    ws_lock(w);
    size_t n = ws_text_of(w, which)->len;
    ws_unlock(w);
    return n;
}

void cx_http_ws_text(cx_u64 h, cx_u32 which, cx_u8* out) {
    wsock* w = ws_of(h);
    ws_lock(w);
    bytes* b = ws_text_of(w, which);
    if (b->len) memcpy(out, b->p, b->len);
    ws_unlock(w);
}

/* Closes the connection with `code` and `reason`, waiting for the server to answer for as long
 * as the connection's timeout, up to 10 seconds, and lets it go. */
void cx_http_ws_close(cx_u64 h, cx_u32 code, const cx_u8* reason, cx_usize reason_len) {
    wsock* w = ws_of(h);
    if (!w) return;
    table_remove(&sockets, h);
    cx_u64 wait = w->timeout_ms < 10000 ? w->timeout_ms : 10000;
    ws_lock(w);
    int was = w->state;
    if (!w->closing) {
        w->closing = 1;
        w->my_code = code;
        if (reason_len && !add(&w->my_reason, reason, reason_len > 123 ? 123 : reason_len)) cx_panic_capacity_held();
    }
    if (w->asking == 1) ws_signal(w); /* its thread waits for the program's word */
    ws_unlock(w);
    ws_wake(w);
    if (w->started) {
        /* The thread ends once the server answers, the time's up, or it fails. */
        cx_u64 deadline = ws_now_ms() + wait + (was == WS_CONNECTING ? w->timeout_ms : 0);
        ws_lock(w);
        while (w->state != WS_CLOSED && ws_sleep(w, deadline)) {
        }
        ws_unlock(w);
#ifdef _WIN32
        WaitForSingleObject(w->thread, INFINITE);
        CloseHandle(w->thread);
#else
        pthread_join(w->thread, NULL);
#endif
    }
    ws_free(w);
}

/* --- TLS connections, behind std.net.tls (CLX-556) ------------------------------------------ *
 *
 * A client's side of TLS for any protocol, over the connections WebSockets have: libcurl's on
 * Linux and macOS, Network.framework's on iOS, and Winsock's with Schannel on Windows. Each checks
 * the server's certificate and its name before the connection is open, against the system's roots
 * or the caller's own. It runs on a thread of its own as a WebSocket does, is waited for, woken
 * and closed by the same calls, and what comes is queued as a WebSocket's binary messages are,
 * though how the bytes are cut up says nothing. */

/* A connection to `host` at `port`, or over the connected socket `given`, for which `port` says
 * nothing. */
static cx_u64 tls_begin_to(cx_i64 given, const cx_u8* host, cx_usize host_len, cx_u32 port, cx_u32 timeout_ms, const cx_u8* trust,
                           cx_usize trust_len, cx_bool judge) {
    wsock* w = ws_new(timeout_ms);
    w->raw = 1;
    w->given = given;
    w->judge = judge;
    if (trust_len) {
        w->trust = malloc(trust_len);
        if (!w->trust) cx_panic_capacity();
        memcpy(w->trust, trust, trust_len);
        w->trust_len = trust_len;
    }
    /* std.http's URL reader reads the host, an IPv6 address in brackets there, once nothing in it
     * can end the host early. */
    int ok = host_len > 0 && host_len <= 255 && port > 0 && port < 65536, colon = 0;
    for (cx_usize i = 0; i < host_len && ok; i++) {
        cx_u8 c = host[i];
        colon = colon || c == ':';
        ok = (c >= '0' && c <= '9') || (c >= 'a' && c <= 'z') || (c >= 'A' && c <= 'Z') || c == '-' || c == '.' || c == '_' || c == ':';
    }
    request r = {0};
    if (ok) {
        char digits[8];
        ws_port_text(port, digits);
        bytes url = {0};
        const char* before = colon ? "https://[" : "https://";
        const char* after = colon ? "]:" : ":";
        if (!add(&url, before, strlen(before)) || !add(&url, host, host_len) || !add(&url, after, strlen(after)) ||
            !add(&url, digits, strlen(digits)) || !add(&url, "/", 1)) {
            cx_panic_capacity();
        }
        ok = parse_url(&r, url.p, url.len);
        free(url.p);
    }
    if (!ok) ws_drop_given(w);
    return ws_begin(w, &r, ok ? 0 : E_BAD_URL);
}

/* Starts connecting to `host`, a name or an address, at `port`. With `trust`, as a request's
 * (CLX-707), it trusts those certificates in place of the system's. */
cx_u64 cx_http_tls_open(const cx_u8* host, cx_usize host_len, cx_u32 port, cx_u32 timeout_ms, const cx_u8* trust, cx_usize trust_len,
                        cx_bool judge) {
    return tls_begin_to(-1, host, host_len, port, timeout_ms, trust, trust_len, judge);
}

/* The same over `socket`, connected already and the connection's from here on: closed with it, or as
 * soon as it doesn't open. `host` is who the server's certificate has to be for. */
cx_u64 cx_http_tls_start(cx_i64 socket, const cx_u8* host, cx_usize host_len, cx_u32 timeout_ms, const cx_u8* trust, cx_usize trust_len,
                         cx_bool judge) {
    return tls_begin_to(socket, host, host_len, 443, timeout_ms, trust, trust_len, judge);
}

/* Whether the program is to say if it takes the server's certificate: 1 if so, 0 while the handshake goes on or
 * once that's over. With `wait`, it waits for that first. */
cx_bool cx_http_tls_asking(cx_u64 h, cx_bool wait) {
    wsock* w = ws_of(h);
    if (!w) return 0;
    ws_lock(w);
    while (wait && w->judge && !w->asking && w->state == WS_CONNECTING) ws_sleep(w, WS_FOREVER);
    int asks = w->asking == 1 && w->state == WS_CONNECTING;
    ws_unlock(w);
    return asks;
}

/* It takes it, so the connection opens. */
void cx_http_tls_accept(cx_u64 h) {
    wsock* w = ws_of(h);
    if (!w) return;
    ws_lock(w);
    if (w->asking == 1) w->asking = 2;
    ws_signal(w);
    ws_unlock(w);
}

/* Sends bytes, or queues them while the connection opens: 0, or what the connection ended with. */
cx_i32 cx_http_tls_send(cx_u64 h, const cx_u8* p, cx_usize n) {
    wsock* w = ws_of(h);
    if (!w) return -1;
    ws_lock(w);
    if (w->state == WS_CLOSED) {
        int error = w->error;
        ws_unlock(w);
        return error;
    }
    if (n && !add(&w->out, p, n)) cx_panic_capacity_held();
    ws_unlock(w);
    if (n) ws_wake(w);
    return 0;
}

/* How many of the bytes sent wait for the connection to take them. */
cx_usize cx_http_tls_unsent(cx_u64 h) {
    wsock* w = ws_of(h);
    if (!w) return 0;
    ws_lock(w);
    size_t n = w->state == WS_CLOSED ? 0 : w->out.len + w->sending;
    ws_unlock(w);
    return n;
}

/* What the handshake agreed, in TLS's numbers: the version for 0, the cipher for 1. */
cx_u32 cx_http_tls_agreed(cx_u64 h, cx_u32 which) {
    wsock* w = ws_of(h);
    if (!w) return 0;
    ws_lock(w);
    /* Known once the handshake is done, which it is while the program is asked too. */
    cx_u32 n = w->state == WS_CONNECTING && !w->asking ? 0 : which ? w->tls_cipher : w->tls_version;
    ws_unlock(w);
    return n;
}
