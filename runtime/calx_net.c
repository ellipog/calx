/* The Calx runtime's TCP networking, behind std.net (D33, D92).
 *
 * A poller owns its connections, and one thread at a time uses it (see net_enter), so each thread
 * with an event loop of its own has its own poller, and they poll at once. The runtime keeps
 * each connection's buffers: what arrived, waiting for `read`, and what `send` queued, waiting
 * for the socket. `poll` reports what happened as events: a connection accepted, an outgoing one
 * open, bytes received, a connection closed, or a waker woke it. On Windows that's IOCP, whose
 * operations complete into the runtime's buffers. On Linux it's edge-triggered epoll, and on macOS
 * a kqueue with EV_CLEAR, which is the same, and the runtime reads and writes when the socket is
 * ready. Either way the program sees the same events.
 *
 * What `send` queues waits for the next poll or flush, so everything a program writes to a
 * connection between two polls goes to the system at once: one `WSASend` or `send` for many
 * writes, which a server that writes many packets a tick needs.
 *
 * `send_file` queues a range of an open file after what's queued: the system sends it from the
 * file without it passing through the program, with TransmitFile on Windows and sendfile on
 * Linux, from a handle of its own to the file. What's written while it goes waits in `after`, and
 * goes once the file has. Files queued while one goes wait in `waiting`, each with what's written
 * after it, and take their turns: on Windows a file's TransmitFile can complete after the other
 * end has every byte and asked for the next, so a server's next file often comes while one is
 * still going.
 *
 * A connection's id is its slot in the poller and the slot's generation, so a stale id never
 * reaches a newer connection in the same slot. A slot is reused only after the poll that
 * reported its `Closed` event, once a graceful close has closed its socket (see linger_start), and,
 * on Windows, once the system has returned every operation.
 *
 * UDP sockets are slots of the same poller (CLX-412), so a program's datagrams come as events
 * in the loop its connections do. Each datagram that arrives waits in the slot's `in`, with the
 * address it came from, until the program takes it, and a `Datagram` event says some did. A
 * datagram is sent at once, unless the socket has no room, when it waits in `out`, each with
 * where it goes and the multicast interface it was sent on, for the socket to take it: on Linux
 * and macOS when it says it's writable, and on Windows by an overlapped WSASendTo at a time.
 *
 * This file is compiled into a program only when it uses std.net, so other programs don't link
 * the socket libraries. */
#ifdef _WIN32
#define WIN32_LEAN_AND_MEAN
#include <winsock2.h>
#include <ws2tcpip.h>
#include <mswsock.h>
#include <afunix.h>
#include <iphlpapi.h>
#include <windows.h>
#include <sddl.h>
#include <aclapi.h>
#include <userenv.h>
#include <wchar.h>
#pragma comment(lib, "ws2_32.lib")
#pragma comment(lib, "iphlpapi.lib")
#pragma comment(lib, "advapi32.lib")
#pragma comment(lib, "userenv.lib")
#undef small /* rpcndr.h's, which these bring in */
#if WINVER < 0x0602
/* mingw-w64's headers aim at Windows 7 unless told otherwise, and declare this only from 8 on.
 * Calx programs need Windows 10, which has it. */
HRESULT WINAPI DeriveAppContainerSidFromAppContainerName(PCWSTR name, PSID* sid);
#endif
#else
#define _GNU_SOURCE
#include <errno.h>
#include <fcntl.h>
#include <ifaddrs.h>
#include <net/if.h>
#include <netdb.h>
#include <netinet/in.h>
#include <netinet/tcp.h>
#include <pthread.h>
#include <signal.h>
#include <sys/ioctl.h>
#include <sys/socket.h>
#include <sys/stat.h>
#include <sys/un.h>
#include <time.h>
#include <unistd.h>
#ifdef __APPLE__
#include <sys/event.h>
#include <sys/types.h>
#include <sys/uio.h>
#ifndef MSG_NOSIGNAL
#define MSG_NOSIGNAL 0 /* each socket has SO_NOSIGPIPE instead */
#endif
#else
#include <sys/epoll.h>
#include <sys/eventfd.h>
#include <sys/sendfile.h>
#endif
#endif
#include <stddef.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "calx_rt.h"

/* After calx_rt.h, which says whether it's iOS. macOS's libproc says what getsockopt won't of a
 * socket there (see socket_listening). iOS's SDK has neither libproc nor netinet/tcp_fsm.h, so
 * the TCP state a listening socket has is given here, 1, as every BSD numbers it. */
#if defined(__APPLE__) && !defined(CX_IOS)
#include <libproc.h>
#elif defined(CX_IOS) && !defined(TCPS_LISTEN)
#define TCPS_LISTEN 1
#endif
#include "calx_probe.h"

int cx_in_parallel(void);
CX_COLD void cx_panic_text(const char* at, const char* message);

enum { EV_ACCEPTED = 1, EV_CONNECTED = 2, EV_RECEIVED = 3, EV_CLOSED = 4, EV_WOKEN = 5, EV_DATAGRAM = 6 };
enum { ERR_IN_USE = 1, ERR_ADDRESS = 2, ERR_REFUSED = 3, ERR_OTHER = 4 };
enum { SLOT_FREE, SLOT_LISTENER, SLOT_CONN, SLOT_UDP };
enum { CONN_CONNECTING, CONN_OPEN, CONN_CLOSING, CONN_CLOSED };

#define NET_NONE 0xFFFFFFFFu
#define NET_INDEX_BITS 24
/* On macOS, the udata of a file `net_watch` added, which no slot's index is. */
#define NET_WATCHED ((void*)~(uintptr_t)0)
#ifndef __APPLE__
/* What epoll watches a connection for. */
#define NET_CONN_EVENTS (EPOLLIN | EPOLLOUT | EPOLLRDHUP | EPOLLET)
#endif
#define NET_RECV 16384 /* bytes read at a time */
#define NET_TURN 262144 /* and from one connection before the others have their turn (CLX-693) */
#define NET_POLL 16777216 /* and from all of them before a poll returns, give or take 64 turns */
#define NET_SEND 1048576 /* the most Windows is given to send at a time, as it takes any length whole */
#define NET_SEND_LOCAL 65536 /* and on a local connection, which doesn't say how much of it has been read */
#define NET_KEEP 65536 /* the most memory a connection keeps for what arrives once it's read */
#define NET_SPARE 1048576 /* and for what it sends, once all of it has gone */
#define NET_GONE 65536 /* how much of a queue has gone before what's left moves to its front */
#define NET_UDP_MAX 65536 /* the most a datagram can hold, and more */
#define NET_UDP_KEEP (1 << 20) /* bytes of datagrams a UDP socket keeps waiting, either way */
#define NET_UDP_AGAIN 5        /* milliseconds until a datagram the system had no memory for is tried again */
#define UDP_HEAD 27 /* before each datagram that arrived: its length, then its address (addr_parts) */

static _Thread_local cx_u32 net_err_kind;
static _Thread_local cx_i32 net_err_code;

static void net_fail(cx_u32 kind, cx_i32 code) {
    net_err_kind = kind;
    net_err_code = code;
}

static void net_check_thread(void) {
    if (cx_in_parallel()) {
        cx_panic_text("std.net", "the network can't be used inside a `parallel for`, since what each iteration "
                                 "saw would depend on timing");
    }
}

/* How many pollers the program has opened, which numbers each. */
static cx_u32 net_count;

static CX_COLD void net_out_of_memory(void) { cx_panic_text("<memory>", "out of memory"); }

static void* net_grow(void* p, size_t* cap, size_t need, size_t size) {
    if (need <= *cap) return p;
    size_t c = *cap ? *cap : 16;
    while (c < need) c *= 2;
    void* q = realloc(p, c * size);
    if (!q) net_out_of_memory();
    *cap = c;
    return q;
}

/* Bytes waiting: the live ones are [at, len). It's how calx_tls.c takes them too. */
typedef cx_tls_buf net_buf;

/* What has gone makes room for more once it's half of the queue, as one that's never empty, such as
 * a client's that reads as fast as it's answered, would keep all it ever held (CLX-883). */
static void buf_append(net_buf* b, const cx_u8* p, size_t n) {
    if (b->at && b->at == b->len) b->at = b->len = 0;
    if (b->at >= NET_GONE && b->at >= b->len - b->at) {
        memmove(b->p, b->p + b->at, b->len - b->at);
        b->len -= b->at;
        b->at = 0;
    }
    b->p = net_grow(b->p, &b->cap, b->len + n, 1);
    memcpy(b->p + b->len, p, n);
    b->len += n;
}

static size_t buf_live(const net_buf* b) { return b->len - b->at; }

static void buf_free(net_buf* b) {
    free(b->p);
    memset(b, 0, sizeof *b);
}

/* A queue all of which has gone. A connection that was sent a lot once doesn't keep the memory. */
static void buf_empty(net_buf* b) {
    b->at = b->len = 0;
    if (b->cap > NET_SPARE) buf_free(b);
}

typedef struct net_slot net_slot;

/* A file queued while another is being sent, from `at`, `left` bytes, with what's written after
 * it, which goes once it has. */
typedef struct net_wait {
#ifdef _WIN32
    HANDLE file;
#else
    int file;
#endif
    cx_u64 at, left;
    net_buf after;
    struct net_wait* next;
} net_wait;

#ifdef _WIN32
/* OP_FILE is a TransmitFile; OP_FREAD and OP_FSEND read a part of a file and send it, where
 * TransmitFile is limited (see files_in_parts). */
enum { OP_ACCEPT = 1, OP_RECV, OP_SEND, OP_CONNECT, OP_FILE, OP_FREAD, OP_FSEND, OP_URECV, OP_USEND };
#define NET_FILE_CHUNK (256 * 1024) /* bytes of a file read and sent at a time, without TransmitFile */
typedef struct {
    OVERLAPPED ov;
    net_slot* slot;
    int op;
} net_op;
#endif

struct net_slot {
    int kind, state;
    cx_u32 index;
    cx_u8 gen;
    int received;  /* a Received event is waiting in this poll */
    int dirty;     /* bytes were queued since the last flush */
    int reported;  /* a poll before this one returned its Closed event */
    /* A graceful close (CLX-530): once what was queued has gone, the write side is shut and what
     * arrives is read and dropped until the other end closes or `linger_until`, a monotonic
     * millisecond, passes. `linger_ms` is how long `close` gave it, and `shared` says the socket
     * was handed out with `cx_net_socket`, so only this program's descriptor closes. */
    int lingering, shared;
    cx_i64 linger_ms, linger_until;
    net_buf in, out;
    net_buf after;  /* what was queued while a file is being sent, which goes after it */
    int has_file;   /* a file is being sent: `file`, from `file_at`, `file_left` bytes */
    cx_u64 file_at, file_left;
    cx_u64 sent;    /* how many bytes the system has taken to send, files' too */
#ifdef _WIN32
    HANDLE file;
#else
    int file;
#endif
    struct net_wait* waiting;  /* files queued after the one being sent, first to last */
    struct net_wait* waiting_last;
    struct sockaddr_storage peer;  /* the other end, from when it opened */
    int has_peer;
    /* A connection's TLS (CLX-374), driven through `tls_ops`, and what the program wrote that
     * waits to be sealed into records: until the next flush, and until the handshake is done. A
     * listener's certificate, for the connections it accepts, with the ALPN protocols offered. */
    void* tls;
    const cx_tls_ops_t* tls_ops;
    net_buf clear;
    /* `tls_wait`: the program closed it during the handshake, with bytes to send after it, so the
     * close waits for the handshake, until `linger_until` at most. `tls_end`: the client sent
     * close_notify with what's waiting to be read, so the close waits for the next poll, which
     * sends what the program wrote in answer. */
    int tls_wait, tls_end;
    void* tls_cert;
    cx_u8* alpn;
    size_t alpn_len;
    /* A UDP socket's family and whether it's IPv6 alone, and the multicast interface the
     * program asked for and the one the socket has, which a queued datagram's can differ from. */
    int ufamily, uv6only;
    cx_u32 mif_cur, mif_set;
#ifdef _WIN32
    cx_u8* ubuf;  /* where a datagram is received, NET_UDP_MAX bytes */
    struct sockaddr_storage ufrom, uto;  /* where it came from, and where the one in flight goes */
    int ufrom_len, uto_len;
    SOCKET s;
    int pending;  /* operations the system still holds */
    int sending;
    int receiving;  /* a receive is pending */
    int letting;    /* `cx_net_let_go` cancelled the receive, and waits for the system to return it */
    net_op rop, sop, cop;
    net_buf fly;  /* what the send in flight is sending */
    cx_u8* fbuf;  /* the part of the file read and being sent, [fbuf_at, fbuf_len), without TransmitFile */
    DWORD fbuf_len, fbuf_at;
    SOCKET accept_s;
    /* A local connection or listener (CLX-480): a named pipe, whose handle is in `s`, and for a
     * listener in `accept_s` the instance waiting for the next client, its name and the security
     * each instance is made with. */
    int pipe;
    wchar_t* pname;
    PSECURITY_DESCRIPTOR psd;
    int family;
    cx_u8 abuf[2 * (sizeof(SOCKADDR_STORAGE) + 16)];
    cx_u8 rbuf[NET_RECV];
#else
    int fd;
    int writable;
    int again;  /* a UDP socket's send met ENOBUFS, and is tried again at the poller's `udp_again` */
#endif
};

typedef struct {
#ifdef _WIN32
    HANDLE iocp;
#else
    int ep;  /* the epoll, or on macOS the kqueue */
    cx_i64 udp_again;  /* when sends that met ENOBUFS are tried again, a monotonic millisecond, or 0 */
#endif
    net_slot** slots;
    size_t nslots, slots_cap;
    cx_u32* free_ids;
    size_t nfree, free_cap;
    cx_u32* ev; /* events for the next poll, as kind and id pairs */
    size_t nev, ev_cap;
    cx_u32* out; /* the events the last poll returned */
    size_t nout, out_cap;
    cx_u32* retiring; /* slots whose Closed the last poll returned */
    size_t nretiring, retiring_cap;
    cx_u32* dirty; /* connections with bytes queued since the last flush */
    size_t ndirty, dirty_cap;
    cx_u32* linger; /* connections closing gracefully, reading and dropping until the other end closes */
    size_t nlinger, linger_cap;
    size_t taken;   /* bytes this poll has read, at least NET_RECV for each read of a connection */
    int woken;      /* a wake is on its way, set and cleared atomically, so wakes come as one */
    int woke;       /* this poll's events have a Woken already */
    int has_waker;  /* other threads may wake it */
    int busy;       /* a thread is in one of its calls, set and cleared atomically (see net_enter) */
    int signalled;  /* a signal woke it since `cx_net_signalled` last said so, set atomically */
    int freed;      /* `cx_net_release` let its sockets and buffers go: any use panics (CLX-528) */
    cx_u32 number;  /* which of the program's pollers it is, from 1, for telling their connections apart */
#if !defined(_WIN32) && !defined(__APPLE__)
    int wake_fd;    /* the eventfd a wake writes to, once there's a waker; macOS's is in the kqueue */
#endif
} net;

static cx_u32 slot_id(const net_slot* s) { return ((cx_u32)s->gen << NET_INDEX_BITS) | s->index; }

/* Each poller is one thread's at a time (CLX-386). Pollers share nothing, so each thread can have
 * its own, polling at once with no lock between them. One can move to another thread, as a value
 * that's sent does, but two threads in its calls at once would tear its slots and buffers, so each
 * call holds it, and a second thread that finds it held panics rather than race. The acquire and
 * release also hand what one thread did to the next to hold it. A waker's wake holds nothing, since
 * any thread may wake it. */
static net* net_enter(cx_u64 h) {
    net_check_thread();
    net* n = (net*)(uintptr_t)h;
    if (__atomic_load_n(&n->freed, __ATOMIC_ACQUIRE)) cx_panic_text("std.net", "the `Net` was freed");
    int idle = 0;
    if (!CX_PROBED(LOCKS, __atomic_compare_exchange_n(&n->busy, &idle, 1, 0, __ATOMIC_ACQUIRE, __ATOMIC_RELAXED))) {
        cx_panic_text("std.net", "two threads used one `Net` at once: a `Net` is one thread's at a time, so each "
                                 "thread that polls needs its own, and other threads wake it with a `Waker`");
    }
    return n;
}

static void net_leave(net* n) { __atomic_store_n(&n->busy, 0, __ATOMIC_RELEASE); }

/* Milliseconds on a clock that only goes forward. */
static cx_i64 now_ms(void) {
#ifdef _WIN32
    return (cx_i64)GetTickCount64();
#else
    struct timespec ts;
    clock_gettime(CLOCK_MONOTONIC, &ts);
    return (cx_i64)ts.tv_sec * 1000 + ts.tv_nsec / 1000000;
#endif
}

/* --- Graceful close (CLX-530) ----------------------------------------------------------------- *
 *
 * Closing a socket that has input the program hasn't read makes the system answer with a reset,
 * not the end of the stream, and drop what it hadn't sent yet, so the other end can miss the last
 * bytes. So once what a closed connection queued has gone, its write side is shut, which sends
 * the end after those bytes, and what arrives is read and dropped until the other end closes too,
 * or the time `close` gave runs out. Only then does the socket close. The program has its `Closed`
 * when the write side is shut; the slot waits until the socket has closed. */

#define LINGER_FOREVER INT64_MAX

static void linger_start(net* n, net_slot* s) {
    s->lingering = 1;
    s->linger_until = s->linger_ms < 0 ? LINGER_FOREVER : now_ms() + s->linger_ms;
    n->linger = net_grow(n->linger, &n->linger_cap, n->nlinger + 1, sizeof(cx_u32));
    n->linger[n->nlinger++] = s->index;
}

static void linger_stop(net* n, net_slot* s) {
    if (!s->lingering && !s->tls_wait) return;
    s->lingering = s->tls_wait = 0;
    for (size_t i = 0; i < n->nlinger; i++) {
        if (n->linger[i] == s->index) {
            n->linger[i] = n->linger[--n->nlinger];
            break;
        }
    }
}

/* Ends a graceful close: the socket closes, or on Windows its receive is cancelled first. */
static void linger_end(net* n, net_slot* s);

/* `wait`, in milliseconds or forever if it's negative, cut short to when the first graceful
 * close's time runs out. */
static cx_i64 linger_wait(net* n, cx_i64 wait) {
    cx_i64 first = LINGER_FOREVER;
    for (size_t i = 0; i < n->nlinger; i++) {
        cx_i64 until = n->slots[n->linger[i]]->linger_until;
        if (until < first) first = until;
    }
    if (first == LINGER_FOREVER) return wait;
    cx_i64 left = first - now_ms();
    if (left < 0) left = 0;
    return wait < 0 || left < wait ? left : wait;
}

/* A TLS connection the program closed whose handshake ran out of time (see tls_wait_start). */
static void tls_wait_over(net* n, net_slot* s);

/* Ends the graceful closes whose time has run out, and the waits for a TLS handshake. */
static void linger_expire(net* n) {
    if (!n->nlinger) return;
    cx_i64 now = now_ms();
    /* From the last, since ending one moves the last into its place. */
    for (size_t i = n->nlinger; i-- > 0;) {
        net_slot* s = n->slots[n->linger[i]];
        if (s->linger_until > now) continue;
        if (s->tls_wait) tls_wait_over(n, s);
        else linger_end(n, s);
    }
}

/* A new poller's number: never 0, which a connection made from an id has, for any poller. */
static void net_number(net* n) {
    do n->number = __atomic_add_fetch(&net_count, 1, __ATOMIC_RELAXED);
    while (n->number == 0);
}

/* TLS's side of a connection's bytes (CLX-374), below the platforms' parts that call it. */
static void tls_arrived(net* n, net_slot* s, const cx_u8* p, size_t len);
static void tls_begin(net_slot* s, void* cert, const cx_u8* alpn, size_t alpn_len);

static void emit(net* n, cx_u32 kind, net_slot* s) {
    n->ev = net_grow(n->ev, &n->ev_cap, n->nev + 2, sizeof(cx_u32));
    n->ev[n->nev++] = kind;
    n->ev[n->nev++] = slot_id(s);
}

/* A wake arrived. Clearing the flag before the program sees the event means a wake after this
 * one sends another, so none is lost: what a thread queued before waking is there to take once
 * the poll returns. */
static void woke(net* n) {
    __atomic_store_n(&n->woken, 0, __ATOMIC_SEQ_CST);
    if (n->woke) return;
    n->woke = 1;
    n->ev = net_grow(n->ev, &n->ev_cap, n->nev + 2, sizeof(cx_u32));
    n->ev[n->nev++] = EV_WOKEN;
    n->ev[n->nev++] = NET_NONE;
}

static net_slot* new_slot(net* n, int kind) {
    net_slot* s;
    if (n->nfree) {
        s = n->slots[n->free_ids[--n->nfree]];
        cx_u32 index = s->index;
        cx_u8 gen = s->gen;
        memset(s, 0, sizeof *s);
        s->index = index;
        s->gen = (cx_u8)(gen + 1 == 0xFF ? 0 : gen + 1);
    } else {
        if (n->nslots >= ((size_t)1 << NET_INDEX_BITS) - 1) return NULL;
        s = calloc(1, sizeof *s);
        if (!s) net_out_of_memory();
        n->slots = net_grow(n->slots, &n->slots_cap, n->nslots + 1, sizeof *n->slots);
        s->index = (cx_u32)n->nslots;
        n->slots[n->nslots++] = s;
    }
    s->kind = kind;
#ifdef _WIN32
    s->s = INVALID_SOCKET;
    s->accept_s = INVALID_SOCKET;
#else
    s->fd = -1;
#endif
    return s;
}

#ifdef _WIN32
static void close_file(HANDLE f) { CloseHandle(f); }
#else
static void close_file(int f) { close(f); }
#endif

/* Closes the runtime's handle of the file a connection was sending, if it was. */
static void drop_file(net_slot* s) {
    if (!s->has_file) return;
    close_file(s->file);
    s->has_file = 0;
    s->file_left = 0;
}

/* Closes the files waiting their turns, and frees what was written after them. */
static void drop_waiting(net_slot* s) {
    while (s->waiting) {
        net_wait* w = s->waiting;
        s->waiting = w->next;
        close_file(w->file);
        buf_free(&w->after);
        free(w);
    }
    s->waiting_last = NULL;
}

/* The file is sent: what was queued while it went goes next, then the next file waiting, if one
 * is, with what was written after it waiting behind that. `out` is empty then, since the file
 * only starts once it is. */
static void file_done(net_slot* s) {
    drop_file(s);
    net_buf t = s->out;
    s->out = s->after;
    s->after = t;
    s->after.len = s->after.at = 0;
    net_wait* w = s->waiting;
    if (!w) return;
    s->waiting = w->next;
    if (!s->waiting) s->waiting_last = NULL;
    s->has_file = 1;
    s->file = w->file;
    s->file_at = w->at;
    s->file_left = w->left;
    t = s->after;
    s->after = w->after;
    w->after = t;
    buf_free(&w->after);
    free(w);
}

/* Frees a connection's TLS and a listener's ALPN protocols. A certificate is kept until the
 * program ends. */
static void tls_drop(net_slot* s) {
    if (s->tls) (s->tls_ops->free)(s->tls);
    s->tls = NULL;
    buf_free(&s->clear);
    free(s->alpn);
    s->alpn = NULL;
    s->alpn_len = 0;
    s->tls_cert = NULL;
}

static void release_slot(net* n, net_slot* s) {
    drop_file(s);
    drop_waiting(s);
    tls_drop(s);
    buf_free(&s->after);
    buf_free(&s->in);
    buf_free(&s->out);
#ifdef _WIN32
    buf_free(&s->fly);
    free(s->fbuf);
    s->fbuf = NULL;
    s->fbuf_at = s->fbuf_len = 0;
    free(s->ubuf);
    s->ubuf = NULL;
    free(s->pname);
    s->pname = NULL;
    if (s->psd) LocalFree(s->psd);
    s->psd = NULL;
#endif
    s->kind = SLOT_FREE;
    n->free_ids = net_grow(n->free_ids, &n->free_cap, n->nfree + 1, sizeof(cx_u32));
    n->free_ids[n->nfree++] = s->index;
}

static net_slot* conn_of(net* n, cx_u32 id) {
    cx_u32 index = id & (((cx_u32)1 << NET_INDEX_BITS) - 1);
    if (index >= n->nslots) return NULL;
    net_slot* s = n->slots[index];
    if (s->kind != SLOT_CONN || s->gen != (cx_u8)(id >> NET_INDEX_BITS) || s->reported) return NULL;
    return s;
}

/* Resolves `host`, which isn't NUL-terminated, to an address for TCP, or for UDP if `dgram`. An
 * empty host is every address. */
static struct addrinfo* resolve(const cx_u8* host, cx_usize len, cx_u16 port, int passive, int dgram) {
    char name[256], service[8];
    if (len >= sizeof name) {
        net_fail(ERR_ADDRESS, 0);
        return NULL;
    }
    /* A name or an address has only these characters, so anything else fails without asking a
       name server. ':' and '%' are for IPv6 addresses and their zones. */
    for (cx_usize i = 0; i < len; i++) {
        cx_u8 c = host[i];
        int ok = (c >= 'a' && c <= 'z') || (c >= 'A' && c <= 'Z') || (c >= '0' && c <= '9') ||
                 c == '.' || c == '-' || c == '_' || c == ':' || c == '%';
        if (!ok) {
            net_fail(ERR_ADDRESS, 0);
            return NULL;
        }
    }
    memcpy(name, host, len);
    name[len] = 0;
    int k = 0;
    char digits[8];
    unsigned p = port;
    do {
        digits[k++] = (char)('0' + p % 10);
        p /= 10;
    } while (p);
    for (int i = 0; i < k; i++) service[i] = digits[k - 1 - i];
    service[k] = 0;
    struct addrinfo hints;
    memset(&hints, 0, sizeof hints);
    hints.ai_family = AF_UNSPEC;
    hints.ai_socktype = dgram ? SOCK_DGRAM : SOCK_STREAM;
    hints.ai_protocol = dgram ? IPPROTO_UDP : IPPROTO_TCP;
    if (passive) hints.ai_flags = AI_PASSIVE;
    struct addrinfo* res = NULL;
    if (getaddrinfo(len ? name : NULL, service, &hints, &res) != 0 || !res) {
        net_fail(ERR_ADDRESS, 0);
        return NULL;
    }
    return res;
}

/* The address to listen on. For every address it's the IPv6 one, which takes IPv4 clients too with
 * IPV6_V6ONLY off, since getaddrinfo lists 0.0.0.0 first on Linux and :: first on Windows. */
static const struct addrinfo* listen_addr(const struct addrinfo* a, int every) {
    if (every) {
        for (const struct addrinfo* p = a; p; p = p->ai_next) {
            if (p->ai_family == AF_INET6) return p;
        }
    }
    return a;
}

static cx_u16 local_port(const struct sockaddr_storage* a) {
    if (a->ss_family == AF_INET6) return ntohs(((const struct sockaddr_in6*)a)->sin6_port);
    return ntohs(((const struct sockaddr_in*)a)->sin_port);
}

#ifdef _WIN32
typedef SOCKET net_sock;
typedef int net_socklen;
#define SOCK_OF(s) ((s)->s)
#else
typedef int net_sock;
typedef socklen_t net_socklen;
#define SOCK_OF(s) ((s)->fd)
#endif

/* An address as std.net passes it, 22 bytes: the address in [0, 16), the port in [16, 18) and an
 * IPv6 scope in [18, 22), both big-endian. It gives the family, 4 or 6, or 0 if it isn't IP. An
 * IPv4-mapped IPv6 address, as an IPv4 client of a socket that takes both families has, comes
 * back as IPv4. */
static cx_u32 addr_parts(const struct sockaddr_storage* sa, cx_u8* out) {
    memset(out, 0, 22);
    if (sa->ss_family == AF_INET) {
        const struct sockaddr_in* a = (const struct sockaddr_in*)sa;
        memcpy(out, &a->sin_addr, 4);
        memcpy(out + 16, &a->sin_port, 2);
        return 4;
    }
    if (sa->ss_family != AF_INET6) return 0;
    const struct sockaddr_in6* a = (const struct sockaddr_in6*)sa;
    const cx_u8* b = (const cx_u8*)&a->sin6_addr;
    static const cx_u8 mapped[12] = {0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0xFF, 0xFF};
    memcpy(out + 16, &a->sin6_port, 2);
    if (memcmp(b, mapped, 12) == 0) {
        memcpy(out, b + 12, 4);
        return 4;
    }
    memcpy(out, b, 16);
    cx_u32 scope = (cx_u32)a->sin6_scope_id;
    out[18] = (cx_u8)(scope >> 24);
    out[19] = (cx_u8)(scope >> 16);
    out[20] = (cx_u8)(scope >> 8);
    out[21] = (cx_u8)scope;
    return 6;
}

/* The other way: the address std.net gave, of `family`, for a socket of `sock_family`, which
 * takes an IPv4 address as IPv4-mapped if it's IPv6. 0 for an IPv6 address and an IPv4 socket. */
static int addr_in(const cx_u8* in, cx_u32 family, int sock_family, struct sockaddr_storage* sa, net_socklen* len) {
    memset(sa, 0, sizeof *sa);
    if (family == 4 && sock_family == AF_INET) {
        struct sockaddr_in* a = (struct sockaddr_in*)sa;
        a->sin_family = AF_INET;
        memcpy(&a->sin_addr, in, 4);
        memcpy(&a->sin_port, in + 16, 2);
        *len = (net_socklen)sizeof *a;
        return 1;
    }
    if (sock_family != AF_INET6 || (family != 4 && family != 6)) return 0;
    struct sockaddr_in6* a = (struct sockaddr_in6*)sa;
    a->sin6_family = AF_INET6;
    cx_u8* b = (cx_u8*)&a->sin6_addr;
    if (family == 4) {
        b[10] = b[11] = 0xFF;
        memcpy(b + 12, in, 4);
    } else {
        memcpy(b, in, 16);
        a->sin6_scope_id = ((cx_u32)in[18] << 24) | ((cx_u32)in[19] << 16) | ((cx_u32)in[20] << 8) | in[21];
    }
    memcpy(&a->sin6_port, in + 16, 2);
    *len = (net_socklen)sizeof *a;
    return 1;
}

/* A datagram arrived on a UDP socket: it waits, after its length and where it came from, for the
 * program to take it. One that would put more than NET_UDP_KEEP bytes in waiting is dropped, as
 * the system drops what arrives at a socket whose buffer is full. */
static void udp_arrived(net* n, net_slot* s, const cx_u8* p, size_t len, const struct sockaddr_storage* from) {
    if (buf_live(&s->in) + len + UDP_HEAD > NET_UDP_KEEP) return;
    cx_u8 head[UDP_HEAD];
    cx_u32 l = (cx_u32)len;
    memcpy(head, &l, 4);
    head[4] = (cx_u8)addr_parts(from, head + 5);
    buf_append(&s->in, head, UDP_HEAD);
    if (len) buf_append(&s->in, p, len);
    if (!s->received) {
        s->received = 1;
        emit(n, EV_DATAGRAM, s);
    }
}

/* A datagram waiting to be sent is its length, the multicast interface it was sent on, the
 * length of where it goes, that, then its bytes. */
#define UDP_OUT_HEAD 12

static void udp_queue(net_slot* s, const cx_u8* p, size_t len, const struct sockaddr_storage* to, net_socklen to_len) {
    cx_u32 head[3] = {(cx_u32)len, s->mif_cur, (cx_u32)to_len};
    buf_append(&s->out, (const cx_u8*)head, UDP_OUT_HEAD);
    buf_append(&s->out, (const cx_u8*)to, (size_t)to_len);
    if (len) buf_append(&s->out, p, len);
}

/* Moves what's left to the start of a buffer read from its front, once most of it has been. */
static void buf_compact(net_buf* b) {
    if (b->at < 65536 || b->at < b->len / 2) return;
    memmove(b->p, b->p + b->at, b->len - b->at);
    b->len -= b->at;
    b->at = 0;
}

/* Sets the interface the socket's multicast datagrams go out on, by its index, 0 for the system's
 * choice: 1 if it could. */
static int set_mif(net_sock fd, int family, int v6only, cx_u32 index) {
    if (family == AF_INET6) {
        unsigned int v = index;
        int ok = setsockopt(fd, IPPROTO_IPV6, IPV6_MULTICAST_IF, (const char*)&v, sizeof v) == 0;
        if (v6only) return ok;
        /* A socket for both families sends IPv4 multicast too, where the system lets it say how. */
    }
#ifdef _WIN32
    DWORD v4 = htonl(index); /* an index is an address in 0.0.0.0/8 */
    int ok4 = setsockopt(fd, IPPROTO_IP, IP_MULTICAST_IF, (const char*)&v4, sizeof v4) == 0;
#elif defined(__APPLE__)
#ifdef IP_MULTICAST_IFINDEX
    unsigned int v4 = index;
    int ok4 = setsockopt(fd, IPPROTO_IP, IP_MULTICAST_IFINDEX, &v4, sizeof v4) == 0;
#else
    /* macOS before IP_MULTICAST_IFINDEX names the interface by an address of its own. */
    struct in_addr at;
    at.s_addr = htonl(INADDR_ANY);
    if (index) {
        struct ifaddrs* all = NULL;
        if (getifaddrs(&all) == 0) {
            for (struct ifaddrs* i = all; i; i = i->ifa_next) {
                if (i->ifa_addr && i->ifa_addr->sa_family == AF_INET && if_nametoindex(i->ifa_name) == index) {
                    at = ((struct sockaddr_in*)i->ifa_addr)->sin_addr;
                    break;
                }
            }
            freeifaddrs(all);
        }
    }
    int ok4 = setsockopt(fd, IPPROTO_IP, IP_MULTICAST_IF, &at, sizeof at) == 0;
#endif
#else
    struct ip_mreqn m;
    memset(&m, 0, sizeof m);
    m.imr_ifindex = (int)index;
    int ok4 = setsockopt(fd, IPPROTO_IP, IP_MULTICAST_IF, &m, sizeof m) == 0;
#endif
    return family == AF_INET6 ? 1 : ok4;
}

/* The socket's multicast interface as a datagram sent on `index` needs it. */
static void udp_mif(net_slot* s, cx_u32 index) {
    if (s->mif_set == index) return;
    if (set_mif(SOCK_OF(s), s->ufamily, s->uv6only, index)) s->mif_set = index;
}

/* Reads the datagram at the front of `out`: where it goes, its interface and its bytes. */
static const cx_u8* udp_front(net_slot* s, size_t* len, cx_u32* mif, struct sockaddr_storage* to, net_socklen* to_len) {
    cx_u32 head[3];
    const cx_u8* at = s->out.p + s->out.at;
    memcpy(head, at, UDP_OUT_HEAD);
    *len = head[0];
    *mif = head[1];
    *to_len = (net_socklen)head[2];
    memset(to, 0, sizeof *to);
    memcpy(to, at + UDP_OUT_HEAD, head[2]);
    return at + UDP_OUT_HEAD + head[2];
}

static void udp_pop(net_slot* s, size_t len, net_socklen to_len) {
    s->out.at += UDP_OUT_HEAD + (size_t)to_len + len;
    if (s->out.at >= s->out.len) s->out.at = s->out.len = 0;
    else buf_compact(&s->out);
}

/* Frees the slots whose Closed event the last poll returned, once nothing else holds them. */
static void retire(net* n) {
    size_t keep = 0;
    for (size_t i = 0; i < n->nretiring; i++) {
        net_slot* s = n->slots[n->retiring[i]];
#ifdef _WIN32
        if (s->pending || s->lingering) {
#else
        if (s->lingering) {
#endif
            n->retiring[keep++] = s->index;
            continue;
        }
        release_slot(n, s);
    }
    n->nretiring = keep;
}

/* At the start of a poll: the connections whose Closed event the last poll returned are done
 * with, since the program has had until now to read what arrived before. */
static void closed_seen(net* n) {
    for (size_t i = 0; i < n->nout; i += 2) {
        if (n->out[i] == EV_CLOSED) {
            net_slot* s = n->slots[n->out[i + 1] & (((cx_u32)1 << NET_INDEX_BITS) - 1)];
            s->reported = 1;
            n->retiring = net_grow(n->retiring, &n->retiring_cap, n->nretiring + 1, sizeof(cx_u32));
            n->retiring[n->nretiring++] = s->index;
        }
    }
    n->nout = 0;
}

/* Hands the events gathered to the program. */
static size_t deliver(net* n) {
    cx_u32* t = n->out;
    size_t tc = n->out_cap;
    n->out = n->ev;
    n->out_cap = n->ev_cap;
    n->nout = n->nev;
    n->ev = t;
    n->ev_cap = tc;
    n->nev = 0;
    n->woke = 0;
    for (size_t i = 0; i < n->nout; i += 2) {
        if (n->out[i] == EV_RECEIVED || n->out[i] == EV_DATAGRAM) {
            n->slots[n->out[i + 1] & (((cx_u32)1 << NET_INDEX_BITS) - 1)]->received = 0;
        }
    }
    return n->nout / 2;
}

#ifdef _WIN32

static LPFN_ACCEPTEX accept_ex;
static LPFN_CONNECTEX connect_ex;
static LPFN_TRANSMITFILE transmit_file;
/* Windows for desktops runs only two TransmitFile calls at once, in the whole system, and queues the
 * rest. So a file sent with it waits for as long as any two clients of any programs read nothing, and
 * a program can't see that coming, nor take a call back: one that's cancelled doesn't say how much of
 * the file went. There files go in parts instead, each read and then sent, which copies each byte
 * twice on this thread but waits for no one. Server editions have no such limit. (CLX-199) */
static int files_in_parts; /* also with CALX_NET_FILE_PARTS=1, to test that where TransmitFile isn't limited */
static volatile LONG wsa_ready; /* 0, 1 while starting, 2 when started */

static int net_start(void) {
    if (InterlockedCompareExchange(&wsa_ready, 1, 0) == 0) {
        WSADATA d;
        if (WSAStartup(MAKEWORD(2, 2), &d) != 0) {
            InterlockedExchange(&wsa_ready, 0);
            return 0;
        }
        SOCKET s = WSASocketW(AF_INET, SOCK_STREAM, IPPROTO_TCP, NULL, 0, WSA_FLAG_OVERLAPPED);
        GUID a = WSAID_ACCEPTEX, c = WSAID_CONNECTEX, t = WSAID_TRANSMITFILE;
        DWORD got;
        WSAIoctl(s, SIO_GET_EXTENSION_FUNCTION_POINTER, &a, sizeof a, &accept_ex, sizeof accept_ex, &got, NULL, NULL);
        WSAIoctl(s, SIO_GET_EXTENSION_FUNCTION_POINTER, &c, sizeof c, &connect_ex, sizeof connect_ex, &got, NULL, NULL);
        WSAIoctl(s, SIO_GET_EXTENSION_FUNCTION_POINTER, &t, sizeof t, &transmit_file, sizeof transmit_file, &got, NULL, NULL);
        closesocket(s);
        OSVERSIONINFOEXW v = {0};
        v.dwOSVersionInfoSize = sizeof v;
        v.wProductType = VER_NT_WORKSTATION;
        files_in_parts = VerifyVersionInfoW(&v, VER_PRODUCT_TYPE, VerSetConditionMask(0, VER_PRODUCT_TYPE, VER_EQUAL)) != 0;
        char parts[4];
        if (GetEnvironmentVariableA("CALX_NET_FILE_PARTS", parts, sizeof parts) == 1 && parts[0] == '1') files_in_parts = 1;
        InterlockedExchange(&wsa_ready, 2);
    }
    /* Acquire, so a thread that waited sees the functions the starting one found: volatile
     * orders nothing on Arm (CLX-274). */
    while (__atomic_load_n(&wsa_ready, __ATOMIC_ACQUIRE) == 1) SwitchToThread();
    return __atomic_load_n(&wsa_ready, __ATOMIC_ACQUIRE) == 2;
}

static void fail_os(void) {
    int e = WSAGetLastError();
    net_fail(e == WSAEADDRINUSE ? ERR_IN_USE : e == WSAECONNREFUSED ? ERR_REFUSED
             : e == WSAEADDRNOTAVAIL ? ERR_ADDRESS : ERR_OTHER, e);
}

static void op_reset(net_op* op, net_slot* s, int kind) {
    memset(&op->ov, 0, sizeof op->ov);
    op->slot = s;
    op->op = kind;
}

/* A connection's handle closed: a socket's, or a named pipe's. */
static void close_h(const net_slot* s, SOCKET h) {
    if (s->pipe) CloseHandle((HANDLE)h);
    else closesocket(h);
}

/* Starts a receive into `p`, or a send of it: WSARecv and WSASend on a socket, ReadFile and
 * WriteFile on a pipe. 1 if it's on its way; it completes on the port either way. */
static int recv_into(const net_slot* s, cx_u8* p, DWORD n, OVERLAPPED* ov) {
    if (s->pipe) return ReadFile((HANDLE)s->s, p, n, NULL, ov) || GetLastError() == ERROR_IO_PENDING;
    WSABUF b = {n, (char*)p};
    DWORD flags = 0;
    return WSARecv(s->s, &b, 1, NULL, &flags, ov, NULL) == 0 || WSAGetLastError() == WSA_IO_PENDING;
}

static int send_from(const net_slot* s, const cx_u8* p, DWORD n, OVERLAPPED* ov) {
    if (s->pipe) return WriteFile((HANDLE)s->s, p, n, NULL, ov) || GetLastError() == ERROR_IO_PENDING;
    WSABUF b = {n, (char*)p};
    return WSASend(s->s, &b, 1, NULL, 0, ov, NULL) == 0 || WSAGetLastError() == WSA_IO_PENDING;
}

/* The memory for a file's parts goes once no file is left to send, so a connection that sent
 * one holds nothing for it. */
static void parts_done(net_slot* s) {
    if (s->has_file || !s->fbuf) return;
    free(s->fbuf);
    s->fbuf = NULL;
}

static void lost(net* n, net_slot* s) {
    if (s->state == CONN_CLOSED) return;
    s->state = CONN_CLOSED;
    linger_stop(n, s); /* a TLS close waiting for its handshake */
    if (s->s != INVALID_SOCKET) {
        close_h(s, s->s); /* what the system holds comes back aborted */
        s->s = INVALID_SOCKET;
    }
    emit(n, EV_CLOSED, s);
}

/* A receive on a connection closing gracefully, whose bytes are dropped. */
static void linger_recv(net* n, net_slot* s) {
    op_reset(&s->rop, s, OP_RECV);
    if (!recv_into(s, s->rbuf, NET_RECV, &s->rop.ov)) {
        linger_end(n, s);
        return;
    }
    s->pending++;
    s->receiving = 1;
}

/* Closes the handle, cancelling first the receive the system holds: closed while one is pending, a
 * socket resets the connection, which can throw away what was sent before the peer read it. It
 * doesn't wait for the receive to come back, as only a poll takes that in, and the program may
 * never poll again (CLX-914). The slot does, before it's freed (see retire). */
static void close_cancelled(net_slot* s) {
    if (s->s == INVALID_SOCKET) return;
    if (s->receiving) CancelIoEx((HANDLE)s->s, &s->rop.ov);
    if (!s->pipe) shutdown(s->s, SD_SEND);
    close_h(s, s->s);
    s->s = INVALID_SOCKET;
}

static void linger_end(net* n, net_slot* s) {
    linger_stop(n, s);
    close_cancelled(s);
}

/* Closes a connection the program closed, once what it queued is sent. Closing a socket while a
 * receive is pending resets the connection, which can throw away what was sent before the peer
 * read it, so a socket's write side is shut and its receives go on, dropping what comes, until
 * the other end closes or the time runs out (see linger_start). A pipe, or a close given no time,
 * cancels the receive and closes at once. */
static void finish(net* n, net_slot* s) {
    if (!s->pipe && s->linger_ms != 0) {
        if (shutdown(s->s, SD_SEND) != 0) {
            lost(n, s);
            return;
        }
        s->state = CONN_CLOSED;
        emit(n, EV_CLOSED, s);
        linger_start(n, s);
        if (!s->receiving) linger_recv(n, s);
        return;
    }
    close_cancelled(s);
    lost(n, s);
}

static void post_recv(net* n, net_slot* s) {
    op_reset(&s->rop, s, OP_RECV);
    if (!recv_into(s, s->rbuf, NET_RECV, &s->rop.ov)) {
        lost(n, s);
        return;
    }
    s->pending++;
    s->receiving = 1;
}

/* How much of `n` bytes the system is given to send at a time. It takes a send whole, however long
 * it is and whether or not the other end reads, so in parts what's left of it can be told. */
static DWORD send_part(const net_slot* s, size_t n) {
    size_t most = s->pipe || s->family == AF_UNIX ? NET_SEND_LOCAL : NET_SEND;
    return (DWORD)(n < most ? n : most);
}

/* The next part of the file being sent, at its offset: with TransmitFile, at most 1 GiB at a
 * time. Where files go in parts, the rest of the part that was read is sent, or the next one read,
 * NET_FILE_CHUNK bytes, into `fbuf`. The file stays the one being sent until its last part has
 * gone, so what's written after it still waits. */
static void post_file(net* n, net_slot* s) {
    /* A pipe has no TransmitFile, and a Unix socket's isn't documented, so their files go in parts. */
    if (files_in_parts || s->pipe || s->family == AF_UNIX) {
        if (s->fbuf_at < s->fbuf_len) {
            op_reset(&s->sop, s, OP_FSEND);
            if (!send_from(s, s->fbuf + s->fbuf_at, send_part(s, s->fbuf_len - s->fbuf_at), &s->sop.ov)) {
                lost(n, s);
                return;
            }
        } else {
            if (!s->fbuf) {
                s->fbuf = malloc(NET_FILE_CHUNK);
                if (!s->fbuf) net_out_of_memory();
            }
            DWORD part = s->file_left > NET_FILE_CHUNK ? NET_FILE_CHUNK : (DWORD)s->file_left;
            op_reset(&s->sop, s, OP_FREAD);
            s->sop.ov.Offset = (DWORD)s->file_at;
            s->sop.ov.OffsetHigh = (DWORD)(s->file_at >> 32);
            if (!ReadFile(s->file, s->fbuf, part, NULL, &s->sop.ov) && GetLastError() != ERROR_IO_PENDING) {
                lost(n, s);
                return;
            }
        }
        s->pending++;
        s->sending = 1;
        return;
    }
    cx_u64 most = (cx_u64)1 << 30;
    DWORD want = (DWORD)(s->file_left > most ? most : s->file_left);
    op_reset(&s->sop, s, OP_FILE);
    s->sop.ov.Offset = (DWORD)s->file_at;
    s->sop.ov.OffsetHigh = (DWORD)(s->file_at >> 32);
    if (!CX_PROBED(SYSTEM, transmit_file(s->s, s->file, want, 0, &s->sop.ov, NULL, 0)) && WSAGetLastError() != WSA_IO_PENDING) {
        lost(n, s);
        return;
    }
    s->pending++;
    s->sending = 1;
}

static void post_send(net* n, net_slot* s) {
    if (s->sending || s->state == CONN_CONNECTING || s->state == CONN_CLOSED) return;
    if (!buf_live(&s->fly)) {
        if (!buf_live(&s->out)) {
            buf_empty(&s->fly);
            buf_empty(&s->out);
            if (s->has_file) post_file(n, s);
            return;
        }
        net_buf t = s->fly;
        s->fly = s->out;
        s->out = t;
        s->out.len = s->out.at = 0;
    }
    op_reset(&s->sop, s, OP_SEND);
    if (!send_from(s, s->fly.p + s->fly.at, send_part(s, buf_live(&s->fly)), &s->sop.ov)) {
        lost(n, s);
        return;
    }
    s->pending++;
    s->sending = 1;
}

static void opened(net* n, net_slot* s) {
    if (!s->pipe) {
        BOOL yes = TRUE;
        setsockopt(s->s, IPPROTO_TCP, TCP_NODELAY, (const char*)&yes, sizeof yes);
        int len = (int)sizeof s->peer;
        s->has_peer = getpeername(s->s, (struct sockaddr*)&s->peer, &len) == 0;
    }
    s->state = CONN_OPEN;
    post_recv(n, s);
    post_send(n, s);
}

/* A new instance of the listener's pipe, for its next client, on the poller's port, or
 * INVALID_HANDLE_VALUE. The first is made alone, so a pipe someone else made already isn't joined. */
static HANDLE pipe_instance(net* n, net_slot* l, int first) {
    SECURITY_ATTRIBUTES sa = {sizeof sa, l->psd, FALSE};
    DWORD mode = PIPE_ACCESS_DUPLEX | FILE_FLAG_OVERLAPPED | (first ? FILE_FLAG_FIRST_PIPE_INSTANCE : 0);
    HANDLE h = CreateNamedPipeW(l->pname, mode, PIPE_TYPE_BYTE | PIPE_READMODE_BYTE | PIPE_WAIT | PIPE_REJECT_REMOTE_CLIENTS,
                                PIPE_UNLIMITED_INSTANCES, 65536, 65536, 0, &sa);
    if (h != INVALID_HANDLE_VALUE && !CreateIoCompletionPort(h, n->iocp, 0, 0)) {
        CloseHandle(h);
        h = INVALID_HANDLE_VALUE;
    }
    return h;
}

/* Waits for the next client on the pipe's instance `h`, or a new one. */
static void accept_pipe(net* n, net_slot* l, HANDLE h) {
    if (h == INVALID_HANDLE_VALUE) h = pipe_instance(n, l, 0);
    if (h == INVALID_HANDLE_VALUE) return;
    l->accept_s = (SOCKET)h;
    op_reset(&l->cop, l, OP_ACCEPT);
    if (!ConnectNamedPipe(h, &l->cop.ov)) {
        DWORD e = GetLastError();
        if (e == ERROR_PIPE_CONNECTED || e == ERROR_NO_DATA) {
            /* A client came before the wait, and may have left again. The wait then queues nothing
             * and leaves the operation's status as pending: say that one came, as it would. */
            l->cop.ov.Internal = 0;
            PostQueuedCompletionStatus(n->iocp, 0, 0, &l->cop.ov);
        } else if (e != ERROR_IO_PENDING) {
            CloseHandle(h);
            l->accept_s = INVALID_SOCKET;
            return;
        }
    }
    l->pending++;
}

static void post_accept(net* n, net_slot* l) {
    if (l->pipe) {
        accept_pipe(n, l, INVALID_HANDLE_VALUE);
        return;
    }
    l->accept_s = WSASocketW(l->family, SOCK_STREAM, l->family == AF_UNIX ? 0 : IPPROTO_TCP, NULL, 0, WSA_FLAG_OVERLAPPED);
    if (l->accept_s == INVALID_SOCKET) return;
    op_reset(&l->cop, l, OP_ACCEPT);
    DWORD got;
    int size = sizeof(SOCKADDR_STORAGE) + 16;
    if (!CX_PROBED(SYSTEM, accept_ex(l->s, l->accept_s, l->abuf, 0, size, size, &got, &l->cop.ov)) && WSAGetLastError() != ERROR_IO_PENDING) {
        closesocket(l->accept_s);
        l->accept_s = INVALID_SOCKET;
        return;
    }
    l->pending++;
    (void)n;
}

/* Keeps a receive pending on a UDP socket, into `ubuf`. A receive that fails at once, as one can
 * after an ICMP error the system still reports, is tried again a few times. */
static void post_udp_recv(net* n, net_slot* s) {
    (void)n;
    for (int tries = 0; tries < 8 && s->state != CONN_CLOSED; tries++) {
        WSABUF b = {NET_UDP_MAX, (char*)s->ubuf};
        DWORD flags = 0;
        s->ufrom_len = (int)sizeof s->ufrom;
        op_reset(&s->rop, s, OP_URECV);
        if (WSARecvFrom(s->s, &b, 1, NULL, &flags, (struct sockaddr*)&s->ufrom, &s->ufrom_len, &s->rop.ov, NULL) == 0 ||
            WSAGetLastError() == WSA_IO_PENDING) {
            s->pending++;
            s->receiving = 1;
            return;
        }
    }
}

/* Sends the datagram at the front of what waits, overlapped, one at a time, each on its own
 * multicast interface. One the system refuses at once is dropped, as one it can't deliver is. */
static void udp_send_queued(net* n, net_slot* s) {
    (void)n;
    while (!s->sending && s->state != CONN_CLOSED && buf_live(&s->out)) {
        size_t len;
        cx_u32 mif;
        const cx_u8* p = udp_front(s, &len, &mif, &s->uto, &s->uto_len);
        s->fly.at = s->fly.len = 0;
        if (len) buf_append(&s->fly, p, len);
        udp_pop(s, len, s->uto_len);
        udp_mif(s, mif);
        WSABUF b = {(ULONG)len, (char*)s->fly.p};
        op_reset(&s->sop, s, OP_USEND);
        if (WSASendTo(s->s, &b, 1, NULL, 0, (struct sockaddr*)&s->uto, s->uto_len, &s->sop.ov, NULL) == 0 ||
            WSAGetLastError() == WSA_IO_PENDING) {
            s->pending++;
            s->sending = 1;
        }
    }
    if (!buf_live(&s->out)) s->out.at = s->out.len = 0;
}

static void completed(net* n, OVERLAPPED_ENTRY* e) {
    net_op* op = (net_op*)e->lpOverlapped;
    net_slot* s = op->slot;
    DWORD bytes = e->dwNumberOfBytesTransferred;
    int ok = op->ov.Internal == 0;
    s->pending--;
    switch (op->op) {
        case OP_ACCEPT: {
            SOCKET a = s->accept_s;
            s->accept_s = INVALID_SOCKET;
            if (s->pipe) {
                /* The instance is on the port already, and is the connection now. */
                net_slot* c = ok ? new_slot(n, SLOT_CONN) : NULL;
                if (!c) {
                    CloseHandle((HANDLE)a);
                } else {
                    c->pipe = 1;
                    c->s = a;
                    emit(n, EV_ACCEPTED, c);
                    opened(n, c);
                }
                post_accept(n, s);
                break;
            }
            if (!ok) {
                closesocket(a);
            } else {
                setsockopt(a, SOL_SOCKET, SO_UPDATE_ACCEPT_CONTEXT, (const char*)&s->s, sizeof s->s);
                net_slot* c = new_slot(n, SLOT_CONN);
                if (!c || !CreateIoCompletionPort((HANDLE)a, n->iocp, 0, 0)) {
                    closesocket(a);
                } else {
                    c->s = a;
                    c->family = s->family;
                    if (s->tls_cert) tls_begin(c, s->tls_cert, s->alpn, s->alpn_len);
                    emit(n, EV_ACCEPTED, c);
                    opened(n, c);
                }
            }
            post_accept(n, s);
            break;
        }
        case OP_CONNECT:
            if (s->state == CONN_CLOSED) break;
            if (!ok) {
                lost(n, s);
                break;
            }
            setsockopt(s->s, SOL_SOCKET, SO_UPDATE_CONNECT_CONTEXT, NULL, 0);
            emit(n, EV_CONNECTED, s);
            opened(n, s);
            break;
        case OP_RECV:
            n->taken += NET_RECV;
            s->receiving = 0;
            if (s->letting) {
                /* Cancelled, unless it was done first: with bytes, the other end's, or an error. */
                if (ok && bytes) {
                    buf_append(&s->in, s->rbuf, bytes);
                    if (!s->received) {
                        s->received = 1;
                        emit(n, EV_RECEIVED, s);
                    }
                } else if ((cx_u32)op->ov.Internal != 0xC0000120u /* STATUS_CANCELLED */) {
                    lost(n, s);
                }
                break;
            }
            if (s->state == CONN_CLOSED) {
                /* A connection closing gracefully drops what came, and reads on until the end. */
                if (s->lingering && ok && bytes) {
                    linger_recv(n, s);
                    break;
                }
                linger_stop(n, s);
                /* The other end closed, so the socket does too, if it hasn't already. */
                close_cancelled(s);
                break;
            }
            if (!ok || bytes == 0) {
                /* After the client's close_notify, the end of its stream leaves what the program
                 * may still send to go (see tls_arrived). */
                if (ok && s->tls_end) break;
                lost(n, s);
                break;
            }
            if (s->tls) {
                tls_arrived(n, s, s->rbuf, bytes);
            } else {
                buf_append(&s->in, s->rbuf, bytes);
                if (!s->received) {
                    s->received = 1;
                    emit(n, EV_RECEIVED, s);
                }
            }
            /* TLS may have closed it, and a graceful close has its own receive going. */
            if (s->state != CONN_CLOSED && !s->receiving) post_recv(n, s);
            break;
        case OP_SEND:
            s->sending = 0;
            if (s->state == CONN_CLOSED) break;
            if (!ok) {
                lost(n, s);
                break;
            }
            s->sent += bytes;
            s->fly.at += bytes;
            if (s->fly.at >= s->fly.len) s->fly.at = s->fly.len = 0;
            post_send(n, s);
            if (s->state == CONN_CLOSING && !s->sending) finish(n, s);
            break;
        case OP_FILE:
            s->sending = 0;
            if (s->state == CONN_CLOSED) break;
            /* A file shorter than the range would leave the other end waiting for the rest. */
            if (!ok || bytes == 0) {
                lost(n, s);
                break;
            }
            s->sent += bytes;
            s->file_at += bytes;
            s->file_left -= bytes < s->file_left ? bytes : s->file_left;
            if (!s->file_left) {
                file_done(s);
                parts_done(s);
            }
            post_send(n, s);
            if (s->state == CONN_CLOSING && !s->sending) finish(n, s);
            break;
        case OP_FREAD:
            s->sending = 0;
            if (s->state == CONN_CLOSED) break;
            /* A file shorter than the range, as with TransmitFile. */
            if (!ok || bytes == 0) {
                lost(n, s);
                break;
            }
            s->fbuf_at = 0;
            s->fbuf_len = bytes;
            s->file_at += bytes;
            s->file_left -= bytes < s->file_left ? bytes : s->file_left;
            post_file(n, s);
            break;
        case OP_FSEND:
            s->sending = 0;
            if (s->state == CONN_CLOSED) break;
            if (!ok) {
                lost(n, s);
                break;
            }
            s->sent += bytes;
            s->fbuf_at += bytes;
            if (s->fbuf_at >= s->fbuf_len) {
                s->fbuf_at = s->fbuf_len = 0;
                if (!s->file_left) {
                    file_done(s);
                    parts_done(s);
                }
            }
            post_send(n, s);
            if (s->state == CONN_CLOSING && !s->sending) finish(n, s);
            break;
        case OP_URECV:
            s->receiving = 0;
            if (s->state == CONN_CLOSED) break;
            /* A datagram cut short, too big for the buffer, comes back as an error, and is dropped. */
            if (ok) udp_arrived(n, s, s->ubuf, bytes, &s->ufrom);
            post_udp_recv(n, s);
            break;
        case OP_USEND:
            s->sending = 0;
            if (s->state == CONN_CLOSED) break;
            udp_send_queued(n, s);
            break;
    }
}

/* Waits until something the program is told of happens, or the time is up. Some completions are
 * the runtime's own, such as a send or a cancelled receive finishing, and give no event, so
 * those don't end the wait. */
static void wait_events(net* n, cx_i64 timeout_ms) {
    n->taken = 0;
    ULONGLONG deadline = timeout_ms > 0 ? GetTickCount64() + (ULONGLONG)timeout_ms : 0;
    DWORD wait = timeout_ms < 0 ? INFINITE : timeout_ms > 0x7FFFFFFF ? 0x7FFFFFFF : (DWORD)timeout_ms;
    for (;;) {
        OVERLAPPED_ENTRY entries[64];
        ULONG got = 0;
        /* A graceful close whose time runs out ends the wait, to close its socket. */
        DWORD w = n->nlinger ? (DWORD)linger_wait(n, wait == INFINITE ? -1 : (cx_i64)wait) : wait;
        if (GetQueuedCompletionStatusEx(n->iocp, entries, 64, &got, w, FALSE)) {
            /* A wake is posted with no operation. */
            for (ULONG i = 0; i < got; i++) {
                if (entries[i].lpOverlapped) completed(n, &entries[i]);
                else woke(n);
            }
            if (got == 64 && n->taken < NET_POLL) {
                /* There may be more already, but no more than a poll's share: enough connections
                 * that send as fast as they're read would never let it end (CLX-693). */
                wait = 0;
                continue;
            }
        } else if (GetLastError() != WAIT_TIMEOUT) {
            return;
        }
        linger_expire(n);
        if (n->nev || timeout_ms == 0) return;
        if (timeout_ms > 0) {
            ULONGLONG now = GetTickCount64();
            if (now >= deadline) return;
            wait = (DWORD)(deadline - now);
        } else {
            wait = INFINITE;
        }
    }
}

cx_u64 cx_net_open(void) {
    net_check_thread();
    if (!net_start()) {
        net_fail(ERR_OTHER, WSAGetLastError());
        return 0;
    }
    net* n = calloc(1, sizeof *n);
    if (!n) net_out_of_memory();
    net_number(n);
    n->iocp = CreateIoCompletionPort(INVALID_HANDLE_VALUE, NULL, 0, 1);
    if (!n->iocp) {
        net_fail(ERR_OTHER, (cx_i32)GetLastError());
        free(n);
        return 0;
    }
    return (cx_u64)(uintptr_t)n;
}

static cx_i32 net_listen(net* n, const cx_u8* host, cx_usize len, cx_u16 port, net_slot** made) {
    struct addrinfo* a = resolve(host, len, port, 1, 0);
    if (!a) return -1;
    const struct addrinfo* b = listen_addr(a, len == 0);
    SOCKET s = WSASocketW(b->ai_family, SOCK_STREAM, IPPROTO_TCP, NULL, 0, WSA_FLAG_OVERLAPPED);
    if (s == INVALID_SOCKET && b != a) {
        /* No IPv6 on this machine: every IPv4 address, then. */
        b = a;
        s = WSASocketW(b->ai_family, SOCK_STREAM, IPPROTO_TCP, NULL, 0, WSA_FLAG_OVERLAPPED);
    }
    if (s == INVALID_SOCKET) {
        fail_os();
        freeaddrinfo(a);
        return -1;
    }
    BOOL yes = TRUE, no = FALSE;
    setsockopt(s, SOL_SOCKET, SO_EXCLUSIVEADDRUSE, (const char*)&yes, sizeof yes);
    /* An IPv6 listener takes IPv4 clients too, as it does on Linux. */
    if (b->ai_family == AF_INET6) setsockopt(s, IPPROTO_IPV6, IPV6_V6ONLY, (const char*)&no, sizeof no);
    int family = b->ai_family;
    if (bind(s, b->ai_addr, (int)b->ai_addrlen) != 0 || listen(s, SOMAXCONN) != 0 ||
        !CreateIoCompletionPort((HANDLE)s, n->iocp, 0, 0)) {
        fail_os();
        closesocket(s);
        freeaddrinfo(a);
        return -1;
    }
    freeaddrinfo(a);
    struct sockaddr_storage at;
    int at_len = sizeof at;
    getsockname(s, (struct sockaddr*)&at, &at_len);
    net_slot* l = new_slot(n, SLOT_LISTENER);
    if (!l) {
        net_fail(ERR_OTHER, 0);
        closesocket(s);
        return -1;
    }
    l->s = s;
    l->family = family;
    post_accept(n, l);
    if (made) *made = l;
    return local_port(&at);
}

static cx_u32 net_connect(net* n, const cx_u8* host, cx_usize len, cx_u16 port) {
    struct addrinfo* a = resolve(host, len, port, 0, 0);
    if (!a) return NET_NONE;
    SOCKET s = WSASocketW(a->ai_family, SOCK_STREAM, IPPROTO_TCP, NULL, 0, WSA_FLAG_OVERLAPPED);
    struct sockaddr_storage any;
    memset(&any, 0, sizeof any);
    any.ss_family = (ADDRESS_FAMILY)a->ai_family;
    int any_len = a->ai_family == AF_INET6 ? sizeof(struct sockaddr_in6) : sizeof(struct sockaddr_in);
    if (s == INVALID_SOCKET || bind(s, (struct sockaddr*)&any, any_len) != 0 ||
        !CreateIoCompletionPort((HANDLE)s, n->iocp, 0, 0)) {
        fail_os();
        if (s != INVALID_SOCKET) closesocket(s);
        freeaddrinfo(a);
        return NET_NONE;
    }
    net_slot* c = new_slot(n, SLOT_CONN);
    if (!c) {
        net_fail(ERR_OTHER, 0);
        closesocket(s);
        freeaddrinfo(a);
        return NET_NONE;
    }
    c->s = s;
    c->state = CONN_CONNECTING;
    op_reset(&c->cop, c, OP_CONNECT);
    if (!CX_PROBED(SYSTEM, connect_ex(s, a->ai_addr, (int)a->ai_addrlen, NULL, 0, NULL, &c->cop.ov)) && WSAGetLastError() != ERROR_IO_PENDING) {
        freeaddrinfo(a);
        lost(n, c);
        return slot_id(c);
    }
    freeaddrinfo(a);
    c->pending++;
    return slot_id(c);
}

/* --- Local sockets on Windows: named pipes (CLX-480) --------------------------------------- *
 *
 * A local listener is the pipe \\.\pipe\NAME, an instance of it waiting for each next client, and
 * a connection is a connected instance, read and written as a socket is, overlapped on the
 * poller's port. Only this user and the system may open it, and each confinement it allows: its
 * AppContainer's SID may read and write it, but not make instances of it, so it can't stand in
 * for this program, and the pipe's integrity label is low, an AppContainer's. */

/* What a client asks for and an allowed confinement may have: reading, writing and their
 * attributes, without FILE_CREATE_PIPE_INSTANCE, which GENERIC_WRITE would bring. READ_CONTROL is for
 * asking who owns the pipe (local_peer_os). */
#define PIPE_CLIENT (FILE_READ_DATA | FILE_WRITE_DATA | FILE_READ_ATTRIBUTES | FILE_WRITE_ATTRIBUTES | SYNCHRONIZE | READ_CONTROL)

/* The pipe NAME by the path that's \\.\pipe\NAME everywhere: in a confined program, \\.\pipe\ is
 * its container's own pipes (CLX-484), and the device's root is the same for every program. With
 * `dot`, \\.\pipe\NAME, which WaitNamedPipe takes. */
static wchar_t* pipe_path_as(const char* name, int dot) {
    const wchar_t* head = dot ? L"\\\\.\\pipe\\" : L"\\\\?\\GLOBALROOT\\Device\\NamedPipe\\";
    size_t h = wcslen(head);
    int k = MultiByteToWideChar(CP_UTF8, 0, name, -1, NULL, 0);
    wchar_t* w = malloc((size_t)k * sizeof(wchar_t) + (h + 1) * sizeof(wchar_t));
    if (!w) net_out_of_memory();
    wcscpy(w, head);
    MultiByteToWideChar(CP_UTF8, 0, name, -1, w + h, k);
    return w;
}

static wchar_t* pipe_path(const char* name) { return pipe_path_as(name, 0); }

/* `s` added to the wide text `b`, of `cap`, from `*len`. */
static void w_cat(wchar_t** b, size_t* len, size_t* cap, const wchar_t* s) {
    size_t k = wcslen(s);
    *b = net_grow(*b, cap, *len + k + 1, sizeof(wchar_t));
    memcpy(*b + *len, s, (k + 1) * sizeof(wchar_t));
    *len += k;
}

/* The pipe's security: this user and the system, and each confinement in `allow`, names one to a
 * line. The owner is this user, by which a client knows whose it is: left out, it would be the
 * administrators for an elevated program. NULL, having said why, if it can't be made. */
static PSECURITY_DESCRIPTOR pipe_security(const char* allow) {
    HANDLE tok;
    BYTE ub[SECURITY_MAX_SID_SIZE + sizeof(TOKEN_USER)];
    DWORD ul = 0;
    wchar_t* user = NULL;
    if (!OpenProcessToken(GetCurrentProcess(), TOKEN_QUERY, &tok)) return NULL;
    BOOL got = GetTokenInformation(tok, TokenUser, ub, sizeof ub, &ul);
    CloseHandle(tok);
    if (!got || !ConvertSidToStringSidW(((TOKEN_USER*)ub)->User.Sid, &user)) return NULL;
    wchar_t* sddl = NULL;
    size_t len = 0, cap = 0;
    w_cat(&sddl, &len, &cap, L"O:");
    w_cat(&sddl, &len, &cap, user);
    w_cat(&sddl, &len, &cap, L"D:P(A;;GA;;;SY)(A;;GA;;;");
    w_cat(&sddl, &len, &cap, user);
    w_cat(&sddl, &len, &cap, L")");
    LocalFree(user);
    int any = 0, ok = 1;
    for (const char* a = allow; *a && ok;) {
        const char* e = strchr(a, '\n');
        size_t k = e ? (size_t)(e - a) : strlen(a);
        if (k) {
            wchar_t name[80];
            int m = k < 70 ? MultiByteToWideChar(CP_UTF8, 0, a, (int)k, name, 79) : 0;
            PSID sid = NULL;
            wchar_t* s = NULL;
            if (m <= 0) {
                ok = 0;
            } else {
                name[m] = 0;
                ok = SUCCEEDED(DeriveAppContainerSidFromAppContainerName(name, &sid)) && ConvertSidToStringSidW(sid, &s);
            }
            if (ok) {
                wchar_t ace[40];
                swprintf(ace, 40, L"(A;;0x%lx;;;", (unsigned long)PIPE_CLIENT);
                w_cat(&sddl, &len, &cap, ace);
                w_cat(&sddl, &len, &cap, s);
                w_cat(&sddl, &len, &cap, L")");
                any = 1;
            }
            if (s) LocalFree(s);
            if (sid) FreeSid(sid);
        }
        a += k + (e ? 1 : 0);
    }
    if (any) w_cat(&sddl, &len, &cap, L"S:(ML;;NW;;;LW)");
    PSECURITY_DESCRIPTOR sd = NULL;
    if (ok && !ConvertStringSecurityDescriptorToSecurityDescriptorW(sddl, SDDL_REVISION_1, &sd, NULL)) sd = NULL;
    free(sddl);
    return sd;
}

/* --- Unix sockets at a path on Windows (CLX-382) ------------------------------------------- *
 *
 * Windows 10 1803 and later have AF_UNIX stream sockets, at a path in the file system, as Docker
 * and WSL use them. A local name with a '/', '\' or ':' in it is one, as a name with a '/' is
 * on Linux and macOS. It's a socket on the poller's port like a TCP one: accepted with AcceptEx,
 * read and written with WSARecv and WSASend. Its connect is a plain one, which a local socket
 * answers at once, as Go's runtime does, since ConnectEx is TCP's alone. */

#ifndef IO_REPARSE_TAG_AF_UNIX
#define IO_REPARSE_TAG_AF_UNIX 0x80000023L
#endif

static int unix_addr(const char* path, struct sockaddr_un* a) {
    memset(a, 0, sizeof *a);
    a->sun_family = AF_UNIX;
    size_t k = strlen(path);
    if (k >= sizeof a->sun_path) {
        net_fail(ERR_ADDRESS, WSAENAMETOOLONG);
        return 0;
    }
    memcpy(a->sun_path, path, k + 1);
    return 1;
}

/* The UTF-8 path as Windows' file functions take it, or NULL. */
static wchar_t* wide_path(const char* path) {
    int k = MultiByteToWideChar(CP_UTF8, 0, path, -1, NULL, 0);
    wchar_t* w = k > 0 ? malloc((size_t)k * sizeof(wchar_t)) : NULL;
    if (w) MultiByteToWideChar(CP_UTF8, 0, path, -1, w, k);
    return w;
}

/* Removes the file at `path` if it's a Unix socket's, a reparse point with AF_UNIX's tag, which a
 * program that has ended left behind: another file there stays, and bind fails on it. */
static void drop_old_socket(const char* path) {
    wchar_t* w = wide_path(path);
    if (!w) return;
    WIN32_FIND_DATAW d;
    HANDLE f = FindFirstFileW(w, &d);
    int is = f != INVALID_HANDLE_VALUE && (d.dwFileAttributes & FILE_ATTRIBUTE_REPARSE_POINT) && d.dwReserved0 == IO_REPARSE_TAG_AF_UNIX;
    if (f != INVALID_HANDLE_VALUE) FindClose(f);
    if (is) DeleteFileW(w);
    free(w);
}

static cx_i32 listen_unix(net* n, const char* path) {
    struct sockaddr_un a;
    if (!unix_addr(path, &a)) return -1;
    /* A socket left by a program that has ended is taken over; one that's listening isn't. */
    SOCKET probe = WSASocketW(AF_UNIX, SOCK_STREAM, 0, NULL, 0, 0);
    int live = probe != INVALID_SOCKET && connect(probe, (struct sockaddr*)&a, (int)sizeof a) == 0;
    if (probe != INVALID_SOCKET) closesocket(probe);
    if (live) {
        net_fail(ERR_IN_USE, WSAEADDRINUSE);
        return -1;
    }
    drop_old_socket(path);
    SOCKET s = WSASocketW(AF_UNIX, SOCK_STREAM, 0, NULL, 0, WSA_FLAG_OVERLAPPED);
    if (s == INVALID_SOCKET || bind(s, (struct sockaddr*)&a, (int)sizeof a) != 0 || listen(s, SOMAXCONN) != 0 ||
        !CreateIoCompletionPort((HANDLE)s, n->iocp, 0, 0)) {
        fail_os();
        if (s != INVALID_SOCKET) closesocket(s);
        return -1;
    }
    net_slot* l = new_slot(n, SLOT_LISTENER);
    if (!l) {
        net_fail(ERR_OTHER, 0);
        closesocket(s);
        return -1;
    }
    l->s = s;
    l->family = AF_UNIX;
    post_accept(n, l);
    return 0;
}

static cx_u32 connect_unix(net* n, const char* path) {
    struct sockaddr_un a;
    if (!unix_addr(path, &a)) return NET_NONE;
    SOCKET s = WSASocketW(AF_UNIX, SOCK_STREAM, 0, NULL, 0, WSA_FLAG_OVERLAPPED);
    if (s == INVALID_SOCKET) {
        fail_os();
        return NET_NONE;
    }
    if (connect(s, (struct sockaddr*)&a, (int)sizeof a) != 0) {
        int e = WSAGetLastError();
        /* Nothing listening on it, or no file there. */
        wchar_t* w = wide_path(path);
        int none = w && GetFileAttributesW(w) == INVALID_FILE_ATTRIBUTES;
        free(w);
        net_fail(e == WSAECONNREFUSED || none ? ERR_REFUSED : ERR_OTHER, e);
        closesocket(s);
        return NET_NONE;
    }
    net_slot* c = new_slot(n, SLOT_CONN);
    if (!c || !CreateIoCompletionPort((HANDLE)s, n->iocp, 0, 0)) {
        net_fail(ERR_OTHER, c ? (cx_i32)GetLastError() : 0);
        closesocket(s);
        if (c) release_slot(n, c);
        return NET_NONE;
    }
    c->s = s;
    c->family = AF_UNIX;
    emit(n, EV_CONNECTED, c);
    opened(n, c);
    return slot_id(c);
}

/* Whether a local name is a path: a Unix socket's rather than a named pipe's. */
static int local_is_path(const char* name) { return strpbrk(name, "/\\:") != NULL; }

static cx_i32 listen_local_os(net* n, const char* name, const char* allow) {
    if (local_is_path(name)) return listen_unix(n, name);
    net_slot* l = new_slot(n, SLOT_LISTENER);
    if (!l) {
        net_fail(ERR_OTHER, 0);
        return -1;
    }
    l->pipe = 1;
    l->pname = pipe_path(name);
    l->psd = pipe_security(allow);
    if (!l->psd) {
        net_fail(ERR_OTHER, (cx_i32)GetLastError());
        release_slot(n, l);
        return -1;
    }
    HANDLE h = pipe_instance(n, l, 1);
    if (h == INVALID_HANDLE_VALUE) {
        DWORD e = GetLastError();
        net_fail(e == ERROR_ACCESS_DENIED || e == ERROR_PIPE_BUSY ? ERR_IN_USE : ERR_OTHER, (cx_i32)e);
        release_slot(n, l);
        return -1;
    }
    accept_pipe(n, l, h);
    return 0;
}

static cx_u32 connect_local_os(net* n, const char* name) {
    if (local_is_path(name)) return connect_unix(n, name);
    wchar_t* path = pipe_path(name);
    wchar_t* dot = pipe_path_as(name, 1);
    HANDLE h = INVALID_HANDLE_VALUE;
    DWORD e = 0, access = PIPE_CLIENT;
    /* Every instance may be busy for a moment, between one client and the next instance. A
     * confined program's WaitNamedPipe looks in its own pipes, and doesn't wait. */
    for (int tries = 0; tries < 50; tries++) {
        h = CreateFileW(path, access, 0, NULL, OPEN_EXISTING, FILE_FLAG_OVERLAPPED | SECURITY_SQOS_PRESENT | SECURITY_IDENTIFICATION, NULL);
        if (h != INVALID_HANDLE_VALUE) break;
        e = GetLastError();
        if (e == ERROR_ACCESS_DENIED && (access & READ_CONTROL)) {
            /* A pipe that lets this program read and write it, but not see whose it is. */
            access &= ~(DWORD)READ_CONTROL;
            continue;
        }
        if (e != ERROR_PIPE_BUSY) break;
        if (!WaitNamedPipeW(dot, 100)) Sleep(20);
    }
    free(dot);
    free(path);
    if (h == INVALID_HANDLE_VALUE) {
        net_fail(e == ERROR_FILE_NOT_FOUND || e == ERROR_PIPE_BUSY ? ERR_REFUSED : ERR_OTHER, (cx_i32)e);
        return NET_NONE;
    }
    net_slot* c = new_slot(n, SLOT_CONN);
    if (!c || !CreateIoCompletionPort(h, n->iocp, 0, 0)) {
        net_fail(ERR_OTHER, c ? (cx_i32)GetLastError() : 0);
        CloseHandle(h);
        if (c) release_slot(n, c);
        return NET_NONE;
    }
    c->pipe = 1;
    c->s = (SOCKET)h;
    emit(n, EV_CONNECTED, c);
    opened(n, c);
    return slot_id(c);
}

static void close_now(net_slot* s) {
    if (s->s != INVALID_SOCKET) close_h(s, s->s);
    s->s = INVALID_SOCKET;
    if (s->accept_s != INVALID_SOCKET) close_h(s, s->accept_s);
    s->accept_s = INVALID_SOCKET;
}

static void close_all(net* n) {
    for (size_t i = 0; i < n->nslots; i++) close_now(n->slots[i]);
    /* Wait for the system to give back what it holds, so it writes into nothing freed. */
    for (;;) {
        int held = 0;
        for (size_t i = 0; i < n->nslots; i++) held += n->slots[i]->pending;
        if (!held) break;
        OVERLAPPED_ENTRY entries[64];
        ULONG got = 0;
        if (!GetQueuedCompletionStatusEx(n->iocp, entries, 64, &got, 1000, FALSE)) break;
        for (ULONG i = 0; i < got; i++) {
            net_op* op = (net_op*)entries[i].lpOverlapped;
            if (!op) continue;
            op->slot->pending--;
        }
    }
    CloseHandle(n->iocp);
}

#else

static void fail_os(void) {
    int e = errno;
    net_fail(e == EADDRINUSE ? ERR_IN_USE : e == ECONNREFUSED ? ERR_REFUSED : e == EADDRNOTAVAIL ? ERR_ADDRESS : ERR_OTHER, e);
}

static void lost(net* n, net_slot* s) {
    if (s->state == CONN_CLOSED) return;
    s->state = CONN_CLOSED;
    linger_stop(n, s); /* a TLS close waiting for its handshake */
    if (s->fd >= 0) {
        close(s->fd);
        s->fd = -1;
    }
    emit(n, EV_CLOSED, s);
}

static void linger_end(net* n, net_slot* s) {
    linger_stop(n, s);
    if (s->fd >= 0) {
        close(s->fd);
        s->fd = -1;
    }
}

static void read_later(net* n, net_slot* s);

/* Counts one read of a connection, of `turn` bytes, towards what the poll may take. */
static void took(net* n, size_t turn) { n->taken += turn > NET_RECV ? turn : NET_RECV; }

/* Reads and drops what arrived on a connection closing gracefully, and closes it at the end. */
static void linger_read(net* n, net_slot* s) {
    cx_u8 drop[NET_RECV];
    size_t turn = 0;
    for (;;) {
        if (turn >= NET_TURN) {
            read_later(n, s);
            break;
        }
        ssize_t r = recv(s->fd, drop, sizeof drop, 0);
        if (r > 0) {
            turn += (size_t)r;
        } else if (r == 0 || (errno != EINTR && errno != EAGAIN && errno != EWOULDBLOCK)) {
            linger_end(n, s);
            break;
        } else if (errno != EINTR) {
            break;
        }
    }
    took(n, turn);
}

/* Closes a connection the program closed, once what it queued is sent: gracefully (see
 * linger_start), unless `close` gave it no time, or the socket was handed to another program,
 * whose connection it still is. */
static void finish(net* n, net_slot* s) {
    if (s->shared || s->linger_ms == 0 || shutdown(s->fd, SHUT_WR) != 0) {
        lost(n, s);
        return;
    }
    s->state = CONN_CLOSED;
    emit(n, EV_CLOSED, s);
    linger_start(n, s);
    linger_read(n, s);
}

/* sendfile, giving EPIPE where the other end has gone rather than SIGPIPE, which would end the
 * program without a word: send's MSG_NOSIGNAL has no sendfile form, so the signal is blocked
 * around it, and taken if the call raised it, as calx_proc.c's write_quiet does. sendfile sends
 * in pieces, and one that sent some before the other end went gives back what it sent with the
 * signal raised all the same, so a short count is looked at too. */
static ssize_t sendfile_quiet(int out, int in, off_t* at, size_t n) {
#ifdef __APPLE__
    /* macOS's sendfile takes the file first, and says in `len` what it sent even when it stops
     * early with an error, such as EAGAIN once the socket is full. Each socket's SO_NOSIGPIPE keeps
     * SIGPIPE away, and macOS has no sigtimedwait for the dance below. */
    off_t len = (off_t)n;
    int rc = sendfile(in, out, *at, &len, NULL, 0);
    if (len > 0) {
        *at += len;
        return (ssize_t)len;
    }
    return rc == 0 ? 0 : -1;
#else
    sigset_t pipe_set, old, pending;
    sigemptyset(&pipe_set);
    sigaddset(&pipe_set, SIGPIPE);
    pthread_sigmask(SIG_BLOCK, &pipe_set, &old);
    sigpending(&pending);
    int was = sigismember(&pending, SIGPIPE);
    ssize_t r = sendfile(out, in, at, n);
    int e = errno;
    if (!was && (r < 0 ? e == EPIPE : (size_t)r < n)) {
        struct timespec zero = {0, 0};
        while (sigtimedwait(&pipe_set, NULL, &zero) < 0 && errno == EINTR) {
        }
    }
    pthread_sigmask(SIG_SETMASK, &old, NULL);
    errno = e;
    return r;
#endif
}

/* Asks the system again for what an edge-triggered socket is watched for: to have bytes to read,
 * or room to write with `out`. The next wait reports what's there already. */
static void again(net* n, net_slot* s, int out) {
#ifdef __APPLE__
    struct kevent e;
    EV_SET(&e, s->fd, out ? EVFILT_WRITE : EVFILT_READ, EV_ADD | EV_CLEAR, 0, 0, (void*)(uintptr_t)s->index);
    kevent(n->ep, &e, 1, NULL, 0, NULL);
#else
    (void)out;
    struct epoll_event e;
    memset(&e, 0, sizeof e);
    e.events = NET_CONN_EVENTS;
    e.data.u32 = s->index;
    epoll_ctl(n->ep, EPOLL_CTL_MOD, s->fd, &e);
#endif
}

/* Whether a send that failed can go on later: once the socket has room again, or, as macOS says
 * with ENOBUFS of a connection that's fine, once the system has memory for it. That's no change of
 * the socket's own, so nothing would report it. */
static int send_later(net* n, net_slot* s) {
    if (errno != EAGAIN && errno != EWOULDBLOCK && errno != ENOBUFS) return 0;
    int memory = errno == ENOBUFS;
    s->writable = 0;
    if (memory) again(n, s, 1);
    return 1;
}

static void readable(net* n, net_slot* s);

/* Closes a connection a send failed on. What the other end sent before it went is still with the
 * system, which gives it out after the error, so it's read first (CLX-930): what's there by now and
 * no more, as one that only stopped reading may go on sending. Nothing is sent meanwhile. What came
 * on a socket another program was handed is that program's. */
static void send_failed(net* n, net_slot* s) {
    int left = 0;
    s->writable = 0;
    if (!s->shared && s->state == CONN_OPEN && ioctl(s->fd, FIONREAD, &left) == 0) {
        for (int turns = left / NET_TURN + 1; turns > 0 && s->state == CONN_OPEN; turns--) readable(n, s);
    }
    lost(n, s);
}

static void flush(net* n, net_slot* s) {
    if (s->state == CONN_CONNECTING || s->state == CONN_CLOSED) return;
    for (;;) {
        while (s->writable && buf_live(&s->out)) {
            ssize_t r = send(s->fd, s->out.p + s->out.at, buf_live(&s->out), MSG_NOSIGNAL);
            if (r > 0) {
                s->sent += (cx_u64)r;
                s->out.at += (size_t)r;
            } else if (r < 0 && errno == EINTR) {
                continue;
            } else if (r == 0 || !send_later(n, s)) {
                send_failed(n, s);
                return;
            }
        }
        if (buf_live(&s->out) || !s->has_file) break;
        buf_empty(&s->out);
        while (s->writable && s->file_left) {
            off_t at = (off_t)s->file_at;
            size_t want = s->file_left > ((cx_u64)1 << 30) ? (size_t)1 << 30 : (size_t)s->file_left;
            ssize_t r = sendfile_quiet(s->fd, s->file, &at, want);
            if (r > 0) {
                s->sent += (cx_u64)r;
                s->file_at += (cx_u64)r;
                s->file_left -= (cx_u64)r;
            } else if (r < 0 && errno == EINTR) {
                continue;
            } else if (r == 0) {
                /* A file shorter than the range, which would leave the other end waiting for the
                 * rest. */
                lost(n, s);
                return;
            } else if (!send_later(n, s)) {
                send_failed(n, s);
                return;
            }
        }
        if (s->file_left) break;
        file_done(s);
    }
    if (!buf_live(&s->out) && !s->has_file) {
        buf_empty(&s->out);
        if (s->state == CONN_CLOSING) finish(n, s);
    }
}

/* What a socket is ready for, as `ready` takes it from epoll's or kqueue's events: bytes or the
 * end to read, room to write, or an error or hang-up. */
enum { RD_IN = 1, RD_OUT = 2, RD_ERR = 4 };

/* Watches the socket, edge-triggered: a listener for connections, a connection for reads and
 * writes. */
static int watch(net* n, net_slot* s, int fd, int conn) {
#ifdef __APPLE__
    struct kevent e[2];
    EV_SET(&e[0], fd, EVFILT_READ, EV_ADD | EV_CLEAR, 0, 0, (void*)(uintptr_t)s->index);
    EV_SET(&e[1], fd, EVFILT_WRITE, EV_ADD | EV_CLEAR, 0, 0, (void*)(uintptr_t)s->index);
    return kevent(n->ep, e, conn ? 2 : 1, NULL, 0, NULL);
#else
    struct epoll_event e;
    memset(&e, 0, sizeof e);
    e.events = conn ? NET_CONN_EVENTS : EPOLLIN | EPOLLET;
    e.data.u32 = s->index;
    return epoll_ctl(n->ep, EPOLL_CTL_ADD, fd, &e);
#endif
}

#ifdef __APPLE__
/* A socket made nonblocking and close-on-exec, as Linux's SOCK_NONBLOCK and SOCK_CLOEXEC make it,
 * which macOS has neither of, and with SO_NOSIGPIPE, as it has no MSG_NOSIGNAL. -1, with the
 * socket closed, if it can't be. */
static int own_socket(int fd) {
    if (fd < 0) return -1;
    int yes = 1;
    if (fcntl(fd, F_SETFD, FD_CLOEXEC) != 0 || fcntl(fd, F_SETFL, fcntl(fd, F_GETFL) | O_NONBLOCK) != 0 ||
        setsockopt(fd, SOL_SOCKET, SO_NOSIGPIPE, &yes, sizeof yes) != 0) {
        int e = errno;
        close(fd);
        errno = e;
        return -1;
    }
    return fd;
}
#endif

static int new_socket(int family) {
#ifdef __APPLE__
    return own_socket(socket(family, SOCK_STREAM, IPPROTO_TCP));
#else
    return socket(family, SOCK_STREAM | SOCK_NONBLOCK | SOCK_CLOEXEC, IPPROTO_TCP);
#endif
}

static void opened(net* n, net_slot* s) {
    int yes = 1;
    setsockopt(s->fd, IPPROTO_TCP, TCP_NODELAY, &yes, sizeof yes);
    socklen_t len = sizeof s->peer;
    s->has_peer = getpeername(s->fd, (struct sockaddr*)&s->peer, &len) == 0;
    s->state = CONN_OPEN;
    s->writable = 1;
    flush(n, s);
}

/* Leaves the rest of what a connection has sent for the next poll, once this one has taken
 * NET_TURN of it: a connection that sends as fast as it's read would never be done, and would fill
 * the memory before the program could say it's too much. */
static void read_later(net* n, net_slot* s) { again(n, s, 0); }

/* What arrived on a TLS connection, through TLS, while it's open. */
static void tls_readable(net* n, net_slot* s) {
    cx_u8 buf[NET_RECV];
    int end = 0;
    size_t turn = 0;
    while (s->state == CONN_OPEN || s->state == CONN_CLOSING) {
        if (turn >= NET_TURN) {
            read_later(n, s);
            break;
        }
        ssize_t r = recv(s->fd, buf, sizeof buf, 0);
        if (r > 0) {
            turn += (size_t)r;
            tls_arrived(n, s, buf, (size_t)r);
        } else if (r == 0) {
            /* After the client's close_notify, the end of its stream leaves what the program may
             * still send to go (see tls_arrived). */
            end = !s->tls_end;
            break;
        } else if (errno != EINTR) {
            end = errno != EAGAIN && errno != EWOULDBLOCK;
            break;
        }
    }
    took(n, turn);
    if (end) lost(n, s);
}

static void readable(net* n, net_slot* s) {
    if (s->tls) {
        tls_readable(n, s);
        return;
    }
    int got = 0, end = 0;
    size_t turn = 0;
    for (;;) {
        if (turn >= NET_TURN) {
            read_later(n, s);
            break;
        }
        s->in.p = net_grow(s->in.p, &s->in.cap, s->in.len + NET_RECV, 1);
        size_t room = s->in.cap - s->in.len, left = NET_TURN - turn;
        ssize_t r = recv(s->fd, s->in.p + s->in.len, room < left ? room : left, 0);
        if (r > 0) {
            s->in.len += (size_t)r;
            turn += (size_t)r;
            got = 1;
        } else if (r == 0) {
            end = 1;
            break;
        } else if (errno == EINTR) {
            continue;
        } else {
            end = errno != EAGAIN && errno != EWOULDBLOCK;
            break;
        }
    }
    took(n, turn);
    if (got && !s->received) {
        s->received = 1;
        emit(n, EV_RECEIVED, s);
    }
    if (end) lost(n, s);
}

static void accept_all(net* n, net_slot* l) {
    for (;;) {
#ifdef __APPLE__
        int fd = accept(l->fd, NULL, NULL);
        if (fd >= 0 && own_socket(fd) < 0) continue;
#else
        int fd = accept4(l->fd, NULL, NULL, SOCK_NONBLOCK | SOCK_CLOEXEC);
#endif
        if (fd < 0) {
            if (errno == EINTR || errno == ECONNABORTED) continue;
            return;
        }
        net_slot* c = new_slot(n, SLOT_CONN);
        if (!c) {
            close(fd);
            continue;
        }
        c->fd = fd;
        if (watch(n, c, fd, 1) != 0) {
            close(fd);
            c->fd = -1;
            release_slot(n, c);
            continue;
        }
        if (l->tls_cert) tls_begin(c, l->tls_cert, l->alpn, l->alpn_len);
        emit(n, EV_ACCEPTED, c);
        opened(n, c);
    }
}

/* A UDP send failed with `error`: 1 if the datagram waits, 0 if it's lost. ENOBUFS, which macOS
 * gives, says the system or the interface has no memory for it, not that the socket is full, so
 * nothing becomes writable once there is some. It's tried again a little later instead, as asking
 * at once would keep a poll spinning for as long as an interface is down (CLX-904). */
static int udp_later(net* n, net_slot* s, int error) {
    if (error != EAGAIN && error != EWOULDBLOCK && error != ENOBUFS) return 0;
    s->writable = 0;
    if (error == ENOBUFS) {
        s->again = 1;
        if (!n->udp_again) n->udp_again = now_ms() + NET_UDP_AGAIN;
    }
    return 1;
}

/* Sends the datagrams that waited for room, each on its own multicast interface, while the socket
 * takes them. One the system refuses is dropped, as one it can't deliver is. */
static void udp_flush(net* n, net_slot* s) {
    while (s->writable && s->state != CONN_CLOSED && buf_live(&s->out)) {
        size_t len;
        cx_u32 mif;
        struct sockaddr_storage to;
        net_socklen to_len;
        const cx_u8* p = udp_front(s, &len, &mif, &to, &to_len);
        udp_mif(s, mif);
        ssize_t r = sendto(s->fd, p, len, 0, (struct sockaddr*)&to, to_len);
        if (r < 0 && errno == EINTR) continue;
        if (r < 0 && udp_later(n, s, errno)) break;
        udp_pop(s, len, to_len);
    }
    if (!buf_live(&s->out)) s->out.at = s->out.len = 0;
}

/* Tries the sends that met ENOBUFS again, once it's time. One that meets it again sets the next. */
static void udp_try_again(net* n) {
    if (!n->udp_again || now_ms() < n->udp_again) return;
    n->udp_again = 0;
    for (size_t i = 0; i < n->nslots; i++) {
        net_slot* s = n->slots[i];
        if (s->kind != SLOT_UDP || !s->again) continue;
        s->again = 0;
        s->writable = 1;
        udp_flush(n, s);
    }
}

/* Takes every datagram that has arrived on a UDP socket. */
static void udp_readable(net* n, net_slot* s) {
    static _Thread_local cx_u8* buf;
    if (!buf) {
        buf = malloc(NET_UDP_MAX);
        if (!buf) net_out_of_memory();
    }
    /* Edge-triggered, so until the system has none left. */
    int errors = 0;
    while (errors < 16) {
        struct sockaddr_storage from;
        socklen_t from_len = sizeof from;
        ssize_t r = recvfrom(s->fd, buf, NET_UDP_MAX, 0, (struct sockaddr*)&from, &from_len);
        if (r >= 0) {
            udp_arrived(n, s, buf, (size_t)r, &from);
            errors = 0;
        } else if (errno == EAGAIN || errno == EWOULDBLOCK) {
            break;
        } else if (errno != EINTR) {
            /* One a datagram sent earlier brought back, such as an ICMP unreachable, which reading
             * reports once: the socket goes on. */
            errors++;
        }
    }
}

static void ready(net* n, net_slot* s, cx_u32 e) {
    if (s->kind == SLOT_LISTENER) {
        accept_all(n, s);
        return;
    }
    if (s->kind == SLOT_UDP) {
        if (s->state == CONN_CLOSED) return;
        if (e & (RD_IN | RD_ERR)) udp_readable(n, s);
        if (e & RD_OUT) {
            s->writable = 1;
            udp_flush(n, s);
        }
        return;
    }
    if (s->lingering) {
        if (e & (RD_IN | RD_ERR)) linger_read(n, s);
        return;
    }
    if (s->state == CONN_CLOSED) return;
    if (s->state == CONN_CONNECTING) {
        if (!(e & (RD_OUT | RD_ERR))) return;
        int err = 0;
        socklen_t len = sizeof err;
        if (getsockopt(s->fd, SOL_SOCKET, SO_ERROR, &err, &len) != 0 || err != 0) {
            lost(n, s);
            return;
        }
        emit(n, EV_CONNECTED, s);
        opened(n, s);
    }
    if (e & (RD_IN | RD_ERR)) readable(n, s);
    if (s->state != CONN_CLOSED && (e & RD_OUT)) {
        s->writable = 1;
        flush(n, s);
    }
}

/* Waits until something the program is told of happens, or the time is up. Some readiness is the
 * runtime's own, such as a socket taking more of what's queued, and gives no event, so that
 * doesn't end the wait. */
static void wait_events(net* n, cx_i64 timeout_ms) {
    n->taken = 0;
    cx_i64 deadline = timeout_ms > 0 ? now_ms() + timeout_ms : 0;
    int wait = timeout_ms < 0 ? -1 : timeout_ms > 0x7FFFFFFF ? 0x7FFFFFFF : (int)timeout_ms;
    for (;;) {
        /* A graceful close whose time runs out ends the wait, to close its socket. */
        int w = n->nlinger ? (int)linger_wait(n, wait) : wait;
        if (n->udp_again) {
            cx_i64 left = n->udp_again - now_ms();
            if (left < 0) left = 0;
            if (w < 0 || left < w) w = (int)left;
        }
#ifdef __APPLE__
        struct kevent evs[64];
        struct timespec ts = {w / 1000, (long)(w % 1000) * 1000000};
        int got = kevent(n->ep, NULL, 0, evs, 64, w < 0 ? NULL : &ts);
        if (got < 0 && errno != EINTR) return;
        if (got > 0) {
            for (int i = 0; i < got; i++) {
                if (evs[i].filter == EVFILT_USER || evs[i].udata == NET_WATCHED) {
                    woke(n);  /* EV_CLEAR set it back */
                    continue;
                }
                /* The end, or an error, reads as readable, which finds it, as epoll's RDHUP does. */
                cx_u32 e = evs[i].filter == EVFILT_WRITE ? RD_OUT : RD_IN;
                if (evs[i].flags & (EV_EOF | EV_ERROR)) e |= RD_IN | RD_ERR;
                ready(n, n->slots[(uintptr_t)evs[i].udata], e);
            }
#else
        struct epoll_event evs[64];
        int got = epoll_wait(n->ep, evs, 64, w);
        if (got < 0 && errno != EINTR) return;
        if (got > 0) {
            for (int i = 0; i < got; i++) {
                if (evs[i].data.u32 != NET_NONE) {
                    cx_u32 k = evs[i].events, e = 0;
                    if (k & (EPOLLIN | EPOLLRDHUP | EPOLLHUP | EPOLLERR)) e |= RD_IN;
                    if (k & EPOLLOUT) e |= RD_OUT;
                    if (k & (EPOLLHUP | EPOLLERR)) e |= RD_ERR;
                    ready(n, n->slots[evs[i].data.u32], e);
                    continue;
                }
                /* The eventfd: reading it sets it back to 0. */
                cx_u64 count;
                ssize_t r = read(n->wake_fd, &count, sizeof count);
                (void)r;
                woke(n);
            }
#endif
            if (got == 64 && n->taken < NET_POLL) {
                /* There may be more already, but no more than a poll's share: enough connections
                 * that send as fast as they're read would never let it end (CLX-693). */
                wait = 0;
                continue;
            }
        }
        udp_try_again(n);
        linger_expire(n);
        if (n->nev || timeout_ms == 0) return;
        if (timeout_ms > 0) {
            cx_i64 left = deadline - now_ms();
            if (left <= 0) return;
            wait = left > 0x7FFFFFFF ? 0x7FFFFFFF : (int)left;
        } else {
            wait = -1;
        }
    }
}

cx_u64 cx_net_open(void) {
    net_check_thread();
    net* n = calloc(1, sizeof *n);
    if (!n) net_out_of_memory();
    net_number(n);
#ifdef __APPLE__
    n->ep = kqueue();  /* never inherited by a child, so no close-on-exec needed */
#else
    n->ep = epoll_create1(EPOLL_CLOEXEC);
#endif
    if (n->ep < 0) {
        fail_os();
        free(n);
        return 0;
    }
    return (cx_u64)(uintptr_t)n;
}

static cx_i32 net_listen(net* n, const cx_u8* host, cx_usize len, cx_u16 port, net_slot** made) {
    struct addrinfo* a = resolve(host, len, port, 1, 0);
    if (!a) return -1;
    const struct addrinfo* b = listen_addr(a, len == 0);
    int fd = new_socket(b->ai_family);
    if (fd < 0 && b != a) {
        /* No IPv6 on this machine: every IPv4 address, then. */
        b = a;
        fd = new_socket(b->ai_family);
    }
    int yes = 1, no = 0;
    if (fd >= 0) setsockopt(fd, SOL_SOCKET, SO_REUSEADDR, &yes, sizeof yes);
    if (fd >= 0 && b->ai_family == AF_INET6) setsockopt(fd, IPPROTO_IPV6, IPV6_V6ONLY, &no, sizeof no);
    if (fd < 0 || bind(fd, b->ai_addr, b->ai_addrlen) != 0 || listen(fd, SOMAXCONN) != 0) {
        fail_os();
        if (fd >= 0) close(fd);
        freeaddrinfo(a);
        return -1;
    }
    freeaddrinfo(a);
    struct sockaddr_storage at;
    socklen_t at_len = sizeof at;
    getsockname(fd, (struct sockaddr*)&at, &at_len);
    net_slot* l = new_slot(n, SLOT_LISTENER);
    if (!l || watch(n, l, fd, 0) != 0) {
        fail_os();
        close(fd);
        if (l) release_slot(n, l);
        return -1;
    }
    l->fd = fd;
    if (made) *made = l;
    return local_port(&at);
}

static cx_u32 net_connect(net* n, const cx_u8* host, cx_usize len, cx_u16 port) {
    struct addrinfo* a = resolve(host, len, port, 0, 0);
    if (!a) return NET_NONE;
    int fd = new_socket(a->ai_family);
    if (fd < 0) {
        fail_os();
        freeaddrinfo(a);
        return NET_NONE;
    }
    net_slot* c = new_slot(n, SLOT_CONN);
    if (!c) {
        net_fail(ERR_OTHER, 0);
        close(fd);
        freeaddrinfo(a);
        return NET_NONE;
    }
    c->fd = fd;
    c->state = CONN_CONNECTING;
    int r = connect(fd, a->ai_addr, a->ai_addrlen);
    freeaddrinfo(a);
    if (watch(n, c, fd, 1) != 0 || (r != 0 && errno != EINPROGRESS)) {
        lost(n, c);
    }
    return slot_id(c);
}

/* --- Local sockets on Linux and macOS: Unix sockets (CLX-480) ------------------------------ *
 *
 * A name is a socket in /tmp/calx-local-UID, a folder only this user may use, which a confined
 * program may connect to (std.process's Seatbelt profile allows it on macOS, and Landlock doesn't
 * stop it on Linux); a name with a '/' in it is the socket's own path. */

static int local_addr(const char* name, struct sockaddr_un* a, socklen_t* len, int make) {
    memset(a, 0, sizeof *a);
    a->sun_family = AF_UNIX;
    char path[sizeof a->sun_path + 64];
    if (strchr(name, '/')) {
        snprintf(path, sizeof path, "%s", name);
    } else {
        char dir[64];
        snprintf(dir, sizeof dir, "/tmp/calx-local-%u", (unsigned)getuid());
        if (make && mkdir(dir, 0700) != 0 && errno != EEXIST) {
            fail_os();
            return 0;
        }
        struct stat st;
        if (make && (lstat(dir, &st) != 0 || !S_ISDIR(st.st_mode) || st.st_uid != getuid() || (st.st_mode & 077))) {
            /* Another user's, or open to others: no socket of this one's goes there. */
            net_fail(ERR_OTHER, EACCES);
            return 0;
        }
        snprintf(path, sizeof path, "%s/%s", dir, name);
    }
    if (strlen(path) >= sizeof a->sun_path) {
        net_fail(ERR_ADDRESS, ENAMETOOLONG);
        return 0;
    }
    memcpy(a->sun_path, path, strlen(path) + 1);
    *len = (socklen_t)(offsetof(struct sockaddr_un, sun_path) + strlen(path) + 1);
    return 1;
}

static int unix_socket(void) {
#ifdef __APPLE__
    return own_socket(socket(AF_UNIX, SOCK_STREAM, 0));
#else
    return socket(AF_UNIX, SOCK_STREAM | SOCK_NONBLOCK | SOCK_CLOEXEC, 0);
#endif
}

static cx_i32 listen_local_os(net* n, const char* name, const char* allow) {
    (void)allow; /* any program of this user's may connect, confined or not */
    struct sockaddr_un a;
    socklen_t len;
    if (!local_addr(name, &a, &len, 1)) return -1;
    /* A socket left by a program that has ended is taken over; one that's listening isn't. */
    struct stat st;
    if (lstat(a.sun_path, &st) == 0 && S_ISSOCK(st.st_mode)) {
        int probe = socket(AF_UNIX, SOCK_STREAM, 0);
        int live = probe >= 0 && connect(probe, (struct sockaddr*)&a, len) == 0;
        if (probe >= 0) close(probe);
        if (live) {
            net_fail(ERR_IN_USE, EADDRINUSE);
            return -1;
        }
        unlink(a.sun_path);
    }
    int fd = unix_socket();
    if (fd < 0 || bind(fd, (struct sockaddr*)&a, len) != 0 || listen(fd, SOMAXCONN) != 0) {
        fail_os();
        if (fd >= 0) close(fd);
        return -1;
    }
    net_slot* l = new_slot(n, SLOT_LISTENER);
    if (!l || watch(n, l, fd, 0) != 0) {
        fail_os();
        close(fd);
        if (l) release_slot(n, l);
        return -1;
    }
    l->fd = fd;
    return 0;
}

static cx_u32 connect_local_os(net* n, const char* name) {
    struct sockaddr_un a;
    socklen_t len;
    if (!local_addr(name, &a, &len, 0)) return NET_NONE;
    int fd = unix_socket();
    if (fd < 0) {
        fail_os();
        return NET_NONE;
    }
    int r = connect(fd, (struct sockaddr*)&a, len);
    if (r != 0 && errno != EINPROGRESS && errno != EAGAIN) {
        int e = errno;
        net_fail(e == ENOENT || e == ECONNREFUSED ? ERR_REFUSED : ERR_OTHER, e);
        close(fd);
        return NET_NONE;
    }
    net_slot* c = new_slot(n, SLOT_CONN);
    if (!c) {
        net_fail(ERR_OTHER, 0);
        close(fd);
        return NET_NONE;
    }
    c->fd = fd;
    c->state = CONN_CONNECTING;
    if (watch(n, c, fd, 1) != 0) lost(n, c);
    return slot_id(c);
}

static void close_all(net* n) {
    for (size_t i = 0; i < n->nslots; i++) {
        if (n->slots[i]->fd >= 0) close(n->slots[i]->fd);
    }
#ifndef __APPLE__
    if (n->has_waker) close(n->wake_fd);
#endif
    close(n->ep);
}

#endif

/* --- TLS (CLX-374) ----------------------------------------------------------------------------- *
 *
 * A connection `listen_tls` accepted, or one `start_tls` was called on, is the server's side of a
 * TLS one, which calx_tls.c works out: what arrives goes through it, so `in` holds the application
 * data and a `Received` says some came, and what the program writes waits in `clear`, to be
 * sealed into records when the connection is flushed, so many writes between two polls make few
 * records. What TLS answers on its own, the handshake's messages and alerts, goes at once, since
 * the poll waiting for an event wouldn't otherwise send it. */

/* How long a connection that TLS closes, at the client's close_notify or an alert, waits for the
 * other end to close, as `close` waits by default. */
#define TLS_LINGER_MS 5000

/* How long a connection the program closed during its handshake, with bytes to send after it,
 * waits for the handshake to finish before it closes without them. */
#define TLS_HANDSHAKE_WAIT_MS 10000

static void send_now(net* n, net_slot* s) {
#ifdef _WIN32
    post_send(n, s);
#else
    flush(n, s);
#endif
}

static void tls_begin(net_slot* s, void* cert, const cx_u8* alpn, size_t alpn_len) {
    s->tls_ops = *(const cx_tls_ops_t* const*)cert;
    s->tls = (s->tls_ops->open)(cert, alpn, alpn_len);
    if (!s->tls) net_out_of_memory();
}

/* What the program wrote, sealed into records after what's queued, once the handshake is done. */
static void tls_seal_clear(net_slot* s) {
    if (!buf_live(&s->clear) || !s->tls_ops->ready(s->tls)) return;
    s->tls_ops->seal(s->tls, s->clear.p + s->clear.at, buf_live(&s->clear), &s->out);
    buf_empty(&s->clear);
}

static void close_slot(net* n, net_slot* s, cx_i64 linger_ms);

/* The program closed a connection whose handshake isn't done, with bytes to send after it: the
 * close waits for the handshake, then sends them and close_notify, or for it to fail, which drops
 * them. It waits in the graceful closes' list, which ends a poll's wait when its time is up. */
static void tls_wait_start(net* n, net_slot* s, cx_i64 linger_ms) {
    s->linger_ms = linger_ms;
    s->tls_wait = 1;
    s->linger_until = now_ms() + TLS_HANDSHAKE_WAIT_MS;
    n->linger = net_grow(n->linger, &n->linger_cap, n->nlinger + 1, sizeof(cx_u32));
    n->linger[n->nlinger++] = s->index;
}

static void tls_wait_over(net* n, net_slot* s) {
    linger_stop(n, s);
    (s->tls_ops->close)(s->tls, &s->out);
    close_slot(n, s, 0);
}

/* Bytes from a TLS connection's socket. Once the handshake is done, what the program wrote
 * meanwhile is sealed and sent, and a close the program asked for meanwhile goes after it. When
 * TLS fails, the connection closes after the alert. The client's close_notify ends only what it
 * sends: it's answered with the server's, and the connection closes, at once if nothing came with
 * it to read, or else at the next poll, so what the program writes in answer to that goes first,
 * as RFC 8446 6.1 asks. */
static void tls_arrived(net* n, net_slot* s, const cx_u8* p, size_t len) {
    size_t plain = buf_live(&s->in), wire = buf_live(&s->out);
    int was_ready = s->tls_ops->ready(s->tls);
    cx_i32 r = s->tls_ops->input(s->tls, p, len, &s->in, &s->out);
    if (buf_live(&s->in) > plain && !s->received) {
        s->received = 1;
        emit(n, EV_RECEIVED, s);
    }
    int ready = s->tls_ops->ready(s->tls);
    if (!was_ready && ready) tls_seal_clear(s);
    if (s->tls_wait && (ready || r != CX_TLS_GO)) {
        linger_stop(n, s);
        (s->tls_ops->close)(s->tls, &s->out);
        close_slot(n, s, ready ? s->linger_ms : TLS_LINGER_MS);
        return;
    }
    if (r == CX_TLS_GO || s->state != CONN_OPEN) {
        if (buf_live(&s->out) != wire) send_now(n, s);
        return;
    }
    if (r == CX_TLS_END && ready && s->received) {
        s->tls_end = 1;
        if (!s->dirty) {
            s->dirty = 1;
            n->dirty = net_grow(n->dirty, &n->dirty_cap, n->ndirty + 1, sizeof(cx_u32));
            n->dirty[n->ndirty++] = s->index;
        }
        if (buf_live(&s->out) != wire) send_now(n, s);
        return;
    }
    (s->tls_ops->close)(s->tls, &s->out);
    close_slot(n, s, TLS_LINGER_MS);
}

/* Hands the system what was queued on each connection since the last flush, and closes the TLS
 * ones whose client closed while the program had something to read (see tls_arrived). */
static void send_dirty(net* n) {
    for (size_t i = 0; i < n->ndirty; i++) {
        net_slot* s = n->slots[n->dirty[i]];
        s->dirty = 0;
        if (s->kind != SLOT_CONN) continue;
        if (s->tls) tls_seal_clear(s);
        if (s->tls_end && s->state == CONN_OPEN) {
            (s->tls_ops->close)(s->tls, &s->out);
            close_slot(n, s, TLS_LINGER_MS);
            continue;
        }
#ifdef _WIN32
        post_send(n, s);
#else
        flush(n, s);
#endif
    }
    n->ndirty = 0;
}

/* Closes every socket, and frees the poller. */
void cx_net_free(cx_u64 h) {
    net* n = net_enter(h);
    close_all(n);
    for (size_t i = 0; i < n->nslots; i++) {
        net_slot* s = n->slots[i];
        drop_file(s);
        drop_waiting(s);
        tls_drop(s);
        buf_free(&s->after);
        buf_free(&s->in);
        buf_free(&s->out);
#ifdef _WIN32
        buf_free(&s->fly);
        free(s->fbuf);
        free(s->ubuf);
#endif
        free(s);
    }
    free(n->slots);
    free(n->free_ids);
    free(n->ev);
    free(n->out);
    free(n->linger);
    free(n->retiring);
    free(n->dirty);
    free(n);
}

cx_usize cx_net_poll(cx_u64 h, cx_i64 timeout_ms) {
    net* n = net_enter(h);
    send_dirty(n);
    closed_seen(n);
    retire(n);
    wait_events(n, n->nev ? 0 : timeout_ms);
    size_t got = deliver(n);
    net_leave(n);
    return got;
}

/* What the system has now taken in, bytes into each connection's buffer, accepts and closes
 * noted, without the events handed over: the next poll waits for nothing and returns them. */
void cx_net_pump(cx_u64 h) {
    net* n = net_enter(h);
    send_dirty(n);
    closed_seen(n);
    retire(n);
    wait_events(n, 0);
    net_leave(n);
}
/* What the last poll returned, which the thread that polled reads straight after. */
cx_u32 cx_net_event_kind(cx_u64 h, cx_usize i) { return ((net*)(uintptr_t)h)->out[2 * i]; }
cx_u32 cx_net_event_conn(cx_u64 h, cx_usize i) { return ((net*)(uintptr_t)h)->out[2 * i + 1]; }

/* The poller's number, which std.net puts in each `Conn` it gives, so another poller's is told
 * apart. It never changes, so any thread may ask. */
cx_u32 cx_net_number(cx_u64 h) { return ((net*)(uintptr_t)h)->number; }

cx_usize cx_net_available(cx_u64 h, cx_u32 id) {
    net* n = net_enter(h);
    net_slot* s = conn_of(n, id);
    cx_usize k = s ? buf_live(&s->in) : 0;
    net_leave(n);
    return k;
}

cx_usize cx_net_read(cx_u64 h, cx_u32 id, cx_u8* to, cx_usize max) {
    net* n = net_enter(h);
    net_slot* s = conn_of(n, id);
    size_t k = 0;
    if (s) {
        k = buf_live(&s->in);
        if (k > max) k = max;
        memcpy(to, s->in.p + s->in.at, k);
        s->in.at += k;
        if (s->in.at == s->in.len) {
            s->in.at = s->in.len = 0;
            /* A connection that sent a lot once doesn't keep the memory for it. */
            if (s->in.cap > NET_KEEP) {
                free(s->in.p);
                s->in.p = NULL;
                s->in.cap = 0;
            }
        }
    }
    net_leave(n);
    return k;
}

/* What was queued on a connection that the system hasn't taken yet: on Windows, with what the
 * send in flight still holds. */
static cx_usize queued(const net_slot* s) {
    if (!s) return 0;
    cx_u64 left = buf_live(&s->out) + buf_live(&s->clear) + buf_live(&s->after) + s->file_left;
    for (const net_wait* w = s->waiting; w; w = w->next) left += w->left + buf_live(&w->after);
#ifdef _WIN32
    left += buf_live(&s->fly) + (s->fbuf_len - s->fbuf_at);
#endif
    return (cx_usize)left;
}

cx_usize cx_net_queued(cx_u64 h, cx_u32 id) {
    net* n = net_enter(h);
    net_slot* s = conn_of(n, id);
    /* What a connection that has closed still holds goes with its slot. */
    cx_usize left = s && s->state != CONN_CLOSED ? queued(s) : 0;
    net_leave(n);
    return left;
}

/* Whether bytes have come on the connection that no poll has read yet, as one that has taken its
 * share leaves the rest with the system. */
cx_bool cx_net_unread(cx_u64 h, cx_u32 id) {
    net* n = net_enter(h);
    net_slot* s = conn_of(n, id);
    int more = 0;
    if (s && s->state != CONN_CLOSED) {
#ifdef _WIN32
        more = s->receiving && HasOverlappedIoCompleted(&s->rop.ov);
#else
        int k = 0;
        more = ioctl(s->fd, FIONREAD, &k) == 0 && k > 0;
#endif
    }
    net_leave(n);
    return more != 0;
}

/* How many bytes of what was sent on the connection the other end's system has: what was given to
 * this one, but for what waits in it to be sent or to be acknowledged. A client that stops reading
 * stops that once its buffers are full, and one that reads slowly doesn't, though this system may
 * take nothing more for it for minutes. Negative where the system doesn't say. */
static cx_i64 delivered(const net_slot* s) {
#ifdef _WIN32
    /* A local connection is given little enough at a time that what it has taken says it. */
    if (s->pipe || s->family == AF_UNIX) return (cx_i64)s->sent;
    /* TCP_INFO_v0, which Windows has from 10's 1703 on, and not every SDK. */
    struct {
        int state;
        ULONG mss;
        ULONG64 connected_ms;
        BOOLEAN timestamps;
        ULONG rtt, min_rtt, in_flight, cwnd, snd_wnd, rcv_wnd, rcv_buf;
        ULONG64 out, in;
        ULONG reordered, retransmitted, fast_retransmits, dup_acks, timeouts;
        UCHAR syn_retransmits;
    } info;
    DWORD version = 0, got = 0;
    if (WSAIoctl(s->s, _WSAIORW(IOC_VENDOR, 39), &version, sizeof version, &info, sizeof info, &got, NULL, NULL) != 0) return -1;
    return info.out > info.in_flight ? (cx_i64)(info.out - info.in_flight) : 0;
#else
    int left = 0;
#ifdef __APPLE__
    socklen_t len = sizeof left;
    if (getsockopt(s->fd, SOL_SOCKET, SO_NWRITE, &left, &len) != 0) return -1;
#else
    if (ioctl(s->fd, TIOCOUTQ, &left) != 0) return -1;
#endif
    /* A Unix socket on Linux counts the memory it uses, which is more than the bytes in it. */
    return left > 0 && (cx_u64)left >= s->sent ? 0 : (cx_i64)(s->sent - (cx_u64)(left > 0 ? left : 0));
#endif
}

cx_i64 cx_net_delivered(cx_u64 h, cx_u32 id) {
    net* n = net_enter(h);
    net_slot* s = conn_of(n, id);
    cx_i64 has = s && s->state != CONN_CONNECTING && s->state != CONN_CLOSED ? delivered(s) : -1;
    net_leave(n);
    return has;
}

void cx_net_send(cx_u64 h, cx_u32 id, const cx_u8* p, cx_usize len) {
    net* n = net_enter(h);
    net_slot* s = conn_of(n, id);
    if (s && len != 0 && s->state != CONN_CLOSED && s->state != CONN_CLOSING && !s->tls_wait) {
        buf_append(s->tls ? &s->clear : s->waiting_last ? &s->waiting_last->after : s->has_file ? &s->after : &s->out, p, len);
        if (!s->dirty) {
            s->dirty = 1;
            n->dirty = net_grow(n->dirty, &n->dirty_cap, n->ndirty + 1, sizeof(cx_u32));
            n->dirty[n->ndirty++] = s->index;
        }
    }
    net_leave(n);
}

/* Queues `n` bytes of the open file `file`, from `at`, after what's queued, files too: 0 if the
 * connection is closing or closed, or the file can't be opened again. The runtime's handle is its
 * own, so the program may close its own at once. */
static cx_bool send_file(net* n, cx_u32 id, cx_i64 file, cx_u64 at, cx_u64 len) {
    net_slot* s = conn_of(n, id);
    /* A TLS connection's bytes are sealed by the program's thread, so the system can't send
     * them from the file. */
    if (!s || s->state == CONN_CLOSED || s->state == CONN_CLOSING || s->tls) return 0;
    if (len == 0) return 1;
#ifdef _WIN32
    if (!transmit_file) return 0;
    /* The file opened again, not its handle copied: a copy shares the program's file object,
     * whose position TransmitFile reads from, so two connections sent the same file at once, or
     * the program reading it meanwhile, cut each other short at the end of the file. Opened
     * overlapped, it has no position, and the offset given is the one used. */
    HANDLE copy = ReOpenFile((HANDLE)(intptr_t)file, GENERIC_READ, FILE_SHARE_READ | FILE_SHARE_WRITE | FILE_SHARE_DELETE,
                             FILE_FLAG_OVERLAPPED | FILE_FLAG_SEQUENTIAL_SCAN);
    if (copy == INVALID_HANDLE_VALUE) return 0;
    /* Where its parts may be read, those reads finish on the connections' completion port. */
    if (files_in_parts && !CreateIoCompletionPort(copy, n->iocp, 0, 0)) {
        CloseHandle(copy);
        return 0;
    }
#else
    int copy = dup((int)file);
    if (copy < 0) return 0;
#endif
    if (s->has_file) {
        /* Its turn comes after the file being sent, what's written after that, and any files
         * already waiting. */
        net_wait* w = (net_wait*)calloc(1, sizeof *w);
        if (!w) {
            close_file(copy);
            return 0;
        }
        w->file = copy;
        w->at = at;
        w->left = len;
        if (s->waiting_last) s->waiting_last->next = w;
        else s->waiting = w;
        s->waiting_last = w;
        return 1;
    }
    s->file = copy;
    s->has_file = 1;
    s->file_at = at;
    s->file_left = len;
    if (!s->dirty) {
        s->dirty = 1;
        n->dirty = net_grow(n->dirty, &n->dirty_cap, n->ndirty + 1, sizeof(cx_u32));
        n->dirty[n->ndirty++] = s->index;
    }
    return 1;
}

cx_bool cx_net_send_file(cx_u64 h, cx_u32 id, cx_i64 file, cx_u64 at, cx_u64 len) {
    net* n = net_enter(h);
    cx_bool ok = send_file(n, id, file, at, len);
    net_leave(n);
    return ok;
}

/* Sends what was queued on every connection, without waiting for the next poll. */
void cx_net_flush(cx_u64 h) {
    net* n = net_enter(h);
    send_dirty(n);
    net_leave(n);
}

/* Lets other threads wake the poller's polls: 1 once they can. */
static cx_bool waker(net* n) {
    if (n->has_waker) return 1;
#ifdef __APPLE__
    /* On macOS a wake triggers a user event in the kqueue, which EV_CLEAR sets back once seen. */
    struct kevent e;
    EV_SET(&e, 0, EVFILT_USER, EV_ADD | EV_CLEAR, 0, 0, NULL);
    if (kevent(n->ep, &e, 1, NULL, 0, NULL) != 0) return 0;
#elif !defined(_WIN32)
    /* On Windows a wake is a completion posted to the port, which needs nothing made first. */
    int fd = eventfd(0, EFD_NONBLOCK | EFD_CLOEXEC);
    if (fd < 0) return 0;
    struct epoll_event e;
    memset(&e, 0, sizeof e);
    e.events = EPOLLIN | EPOLLET;
    e.data.u32 = NET_NONE;
    if (epoll_ctl(n->ep, EPOLL_CTL_ADD, fd, &e) != 0) {
        close(fd);
        return 0;
    }
    n->wake_fd = fd;
#endif
    n->has_waker = 1;
    return 1;
}

cx_bool cx_net_waker(cx_u64 h) {
    net* n = net_enter(h);
    cx_bool ok = waker(n);
    net_leave(n);
    return ok;
}

/* Wakes the poller's poll, or its next, from any thread. A wake while one is on its way is
 * part of it. */
void cx_net_wake(cx_u64 h) {
    net_check_thread();
    net* n = (net*)(uintptr_t)h;
    if (__atomic_exchange_n(&n->woken, 1, __ATOMIC_SEQ_CST)) return;
#ifdef _WIN32
    PostQueuedCompletionStatus(n->iocp, 0, 0, NULL);
#elif defined(__APPLE__)
    struct kevent e;
    EV_SET(&e, 0, EVFILT_USER, 0, NOTE_TRIGGER, 0, NULL);
    kevent(n->ep, &e, 1, NULL, 0, NULL);
#else
    cx_u64 one = 1;
    ssize_t r = write(n->wake_fd, &one, sizeof one);
    (void)r;
#endif
}

/* Adds a file of another part's, such as a child's pipe, to the poller's epoll or kqueue, so that
 * it becoming readable (`what` 0) or writable (1) is a wake, or takes it out (2) (CLX-440). It's
 * edge-triggered, so each time more comes is one wake, however much is left unread. Any thread may
 * call it, since it touches only the kernel's set, and a file that's closed leaves the set by
 * itself. Windows has no files to add: what wakes a poller there calls `cx_net_wake`. */
static cx_bool net_watch(cx_u64 h, int fd, int what) {
#ifdef _WIN32
    (void)h, (void)fd, (void)what;
    return 0;
#elif defined(__APPLE__)
    net* n = (net*)(uintptr_t)h;
    struct kevent e[2];
    if (what == 2) {
        EV_SET(&e[0], fd, EVFILT_READ, EV_DELETE, 0, 0, NULL);
        EV_SET(&e[1], fd, EVFILT_WRITE, EV_DELETE, 0, 0, NULL);
        /* One that wasn't there gives ENOENT, which is as good. */
        for (int i = 0; i < 2; i++) kevent(n->ep, &e[i], 1, NULL, 0, NULL);
        return 1;
    }
    EV_SET(&e[0], fd, what ? EVFILT_WRITE : EVFILT_READ, EV_ADD | EV_CLEAR, 0, 0, NET_WATCHED);
    return kevent(n->ep, e, 1, NULL, 0, NULL) == 0;
#else
    net* n = (net*)(uintptr_t)h;
    if (what == 2) {
        epoll_ctl(n->ep, EPOLL_CTL_DEL, fd, NULL);
        return 1;
    }
    struct epoll_event e;
    memset(&e, 0, sizeof e);
    e.events = (what ? EPOLLOUT : EPOLLIN | EPOLLRDHUP) | EPOLLET;
    /* NET_NONE, as the eventfd's: a wake. */
    e.data.u32 = NET_NONE;
    if (epoll_ctl(n->ep, EPOLL_CTL_ADD, fd, &e) == 0) return 1;
    return errno == EEXIST && epoll_ctl(n->ep, EPOLL_CTL_MOD, fd, &e) == 0;
#endif
}

static const cx_net_hooks_t net_hooks = {cx_net_wake, net_watch};

cx_usize cx_net_hooks(void) { return (cx_usize)(uintptr_t)&net_hooks; }

/* Whether every connection has sent what was queued on it, and each the program closed has
 * closed: once a graceful close has seen the other end close or run out of time. */
static int settled(net* n) {
    if (n->nlinger) return 0;
    for (size_t i = 0; i < n->nslots; i++) {
        net_slot* s = n->slots[i];
        if (s->kind == SLOT_UDP && s->state != CONN_CLOSED) {
#ifdef _WIN32
            if (s->sending) return 0;
#endif
            if (buf_live(&s->out)) return 0;
            continue;
        }
        if (s->kind != SLOT_CONN || s->state == CONN_CONNECTING) continue;
        if (s->state == CONN_CLOSING) return 0;
#ifdef _WIN32
        if (s->state == CONN_CLOSED) {
            if (s->s != INVALID_SOCKET) return 0;
            continue;
        }
        if (s->sending) return 0;
#else
        if (s->state == CONN_CLOSED) continue;
#endif
        if (buf_live(&s->out) || buf_live(&s->clear) || s->has_file || s->waiting) return 0;
    }
    return 1;
}

/* Waits up to `timeout_ms`, or forever if it's negative, until what was queued has gone and what
 * was closed has closed, for a program about to end, which would cut both off. 1 if they have.
 * What happens meanwhile is kept for the next poll. */
static cx_bool drain(net* n, cx_i64 timeout_ms) {
#ifdef _WIN32
    ULONGLONG start = GetTickCount64();
#else
    cx_i64 start = now_ms();
#endif
    for (;;) {
        send_dirty(n);
        if (settled(n)) return 1;
#ifdef _WIN32
        cx_i64 spent = (cx_i64)(GetTickCount64() - start);
#else
        cx_i64 spent = now_ms() - start;
#endif
        if (timeout_ms >= 0 && spent >= timeout_ms) return 0;
        cx_i64 slice = timeout_ms < 0 || timeout_ms - spent > 10 ? 10 : timeout_ms - spent;
        wait_events(n, slice);
    }
}

cx_bool cx_net_drain(cx_u64 h, cx_i64 timeout_ms) {
    net* n = net_enter(h);
    cx_bool ok = drain(n, timeout_ms);
    net_leave(n);
    return ok;
}

/* Each signal std.signal handles wakes the poller's poll, as a waker does, from the thread that
 * hears of it. The list is in calx_rt.c, so a program without std.signal needs nothing more. */
void cx_signal_wakes_add(void (*wake)(cx_u64), cx_u64 arg);

/* A signal's wake, which says it was a signal too, for `cx_net_signalled`. Every poller asked to
 * is woken, so each hears of each signal, whichever thread takes it from std.signal. */
static void signal_wake(cx_u64 h) {
    __atomic_store_n(&((net*)(uintptr_t)h)->signalled, 1, __ATOMIC_SEQ_CST);
    cx_net_wake(h);
}

cx_bool cx_net_wake_on_signal(cx_u64 h) {
    net* n = net_enter(h);
    cx_bool ok = waker(n);
    net_leave(n);
    if (ok) cx_signal_wakes_add(signal_wake, h);
    return ok;
}

/* Whether a signal woke the poller since this last said so, which it then forgets. Any thread may
 * ask. */
cx_bool cx_net_signalled(cx_u64 h) {
    return __atomic_exchange_n(&((net*)(uintptr_t)h)->signalled, 0, __ATOMIC_SEQ_CST) != 0;
}

/* Closes an open or opening connection once what was queued has gone (see finish). */
static void close_slot(net* n, net_slot* s, cx_i64 linger_ms) {
    s->linger_ms = linger_ms;
    if (s->state == CONN_CONNECTING) {
        lost(n, s);
        return;
    }
    /* What was queued goes first. */
#ifdef _WIN32
    post_send(n, s);
    if (s->state == CONN_CLOSED) return;
    if (!s->sending && !buf_live(&s->out)) finish(n, s);
    else s->state = CONN_CLOSING;
#else
    flush(n, s);
    if (s->state == CONN_CLOSED) return;
    if (!buf_live(&s->out) && !s->has_file) finish(n, s);
    else s->state = CONN_CLOSING;
#endif
}

static void close_conn(net* n, cx_u32 id, cx_i64 linger_ms) {
    net_slot* s = conn_of(n, id);
    if (!s || s->state == CONN_CLOSED || s->state == CONN_CLOSING || s->tls_wait) return;
    /* A TLS connection's last bytes, then its close_notify, once the handshake is done if they
     * wait for it. */
    if (s->tls) {
        if (buf_live(&s->clear) && !s->tls_ops->ready(s->tls)) {
            tls_wait_start(n, s, linger_ms);
            return;
        }
        tls_seal_clear(s);
        (s->tls_ops->close)(s->tls, &s->out);
    }
    close_slot(n, s, linger_ms);
}

/* Closes the connection once what was queued has gone, then reads and drops what comes for up to
 * `linger_ms` milliseconds, or until the other end closes if it's negative, before the socket
 * closes. 0 closes it at once. */
void cx_net_close(cx_u64 h, cx_u32 id, cx_i64 linger_ms) {
    net* n = net_enter(h);
    close_conn(n, id, linger_ms);
    net_leave(n);
}

/* Closes the connection at once, one `cx_net_close` is still sending for too, and drops what's
 * queued on it, files unread: `cx_net_close` waits for the other end to take that, which one that
 * has stopped reading never does (CLX-823). With no time to linger the system drops what it had
 * taken and sends a reset, unless the socket was handed to another program, whose connection it
 * still is. The queue is freed with the slot, on Windows once the system gives back its part. */
void cx_net_abort(cx_u64 h, cx_u32 id) {
    net* n = net_enter(h);
    net_slot* s = conn_of(n, id);
    if (s && (s->lingering || s->state != CONN_CLOSED)) {
        struct linger none;
        none.l_onoff = 1;
        none.l_linger = 0;
#ifdef _WIN32
        /* A pipe has no such setting: a write waiting in it would go on past the close, for the
         * other end to read, so it's cancelled first. */
        if (s->pipe) CancelIoEx((HANDLE)s->s, NULL);
        else setsockopt(s->s, SOL_SOCKET, SO_LINGER, (const char*)&none, sizeof none);
#else
        if (!s->shared) setsockopt(s->fd, SOL_SOCKET, SO_LINGER, &none, sizeof none);
#endif
        if (s->lingering) linger_end(n, s);
        else lost(n, s);
    }
    net_leave(n);
}

/* The other end of the connection, as it was when the connection opened: 4 or 6 for its family,
 * or 0 if there's no such connection or the system didn't say. The address goes in out[0..16),
 * the port in out[16..18) and an IPv6 scope in out[18..22), both big-endian. An IPv4 client of
 * a socket that listens on IPv6 too comes back as IPv4, not as an IPv4-mapped IPv6 address. */
static cx_u32 peer(const net_slot* s, cx_u8* out) {
    memset(out, 0, 22);
    if (!s || !s->has_peer) return 0;
    return addr_parts(&s->peer, out);
}

cx_u32 cx_net_peer(cx_u64 h, cx_u32 id, cx_u8* out) {
    net* n = net_enter(h);
    cx_u32 family = peer(conn_of(n, id), out);
    net_leave(n);
    return family;
}

/* Who's at the other end of a local connection: 1 if it's this program's user, 0 if it's another or
 * that isn't certain, and -1, with the error, if it isn't an open local connection. The process that
 * opened that end goes in `process`, or 0 where it isn't known. Programs decide by this whom to
 * trust, so whatever can't be found out is a 0. */
#ifdef _WIN32
static int user_of(HANDLE process, BYTE* out, DWORD size) {
    HANDLE tok;
    DWORD got = 0;
    if (!OpenProcessToken(process, TOKEN_QUERY, &tok)) return 0;
    BOOL ok = GetTokenInformation(tok, TokenUser, out, size, &got);
    CloseHandle(tok);
    return ok != 0;
}

/* Whether `user` owns the pipe `h` is a client of. */
static int pipe_is_of(HANDLE h, PSID user) {
    PSID owner = NULL;
    PSECURITY_DESCRIPTOR sd = NULL;
    if (GetSecurityInfo(h, SE_KERNEL_OBJECT, OWNER_SECURITY_INFORMATION, &owner, NULL, NULL, NULL, &sd) != ERROR_SUCCESS) return 0;
    int is = owner && EqualSid(owner, user);
    LocalFree(sd);
    return is;
}

static cx_i32 local_peer_os(net_slot* s, cx_u32* process) {
    ULONG id = 0;
    if (!s->pipe) {
        /* The system gives a number and nothing more. If that process has ended, and another program
         * still holds its end, the number can be anyone's by now. */
        DWORD got = 0;
        if (WSAIoctl(s->s, SIO_AF_UNIX_GETPEERPID, NULL, 0, &id, sizeof id, &got, NULL, NULL) == 0) *process = (cx_u32)id;
        return 0;
    }
    HANDLE h = (HANDLE)s->s;
    DWORD flags = 0;
    if (!GetNamedPipeInfo(h, &flags, NULL, NULL, NULL)) return 0;
    int listener = (flags & PIPE_SERVER_END) != 0;
    if (!(listener ? GetNamedPipeClientProcessId(h, &id) : GetNamedPipeServerProcessId(h, &id))) return 0;
    *process = (cx_u32)id;
    BYTE theirs[SECURITY_MAX_SID_SIZE + sizeof(TOKEN_USER)], mine[SECURITY_MAX_SID_SIZE + sizeof(TOKEN_USER)];
    if (!user_of(GetCurrentProcess(), mine, sizeof mine)) return 0;
    PSID me = ((TOKEN_USER*)mine)->User.Sid;
    /* A pipe's number can be anyone's too, so it isn't enough by itself. Here only this user and the
     * system could connect (pipe_security). A client asks who owns the pipe, which takes the right to
     * restore files, as administrators have, to set to another user. The process counts as well, since
     * an owner can let others make instances of a pipe. */
    if (!listener && !pipe_is_of(h, me)) return 0;
    HANDLE p = OpenProcess(PROCESS_QUERY_LIMITED_INFORMATION, FALSE, id);
    if (!p) return 0;
    cx_i32 same = user_of(p, theirs, sizeof theirs) && EqualSid(me, ((TOKEN_USER*)theirs)->User.Sid);
    CloseHandle(p);
    return same;
}
#else
#ifndef __APPLE__
/* Whether `uid`, as the kernel gave it, is one user's. In a user namespace, as some containers are,
 * every user the namespace has no number for is given as the overflow uid, root too. That's 65534
 * unless the machine says otherwise, and a program can itself be that user there. */
static int is_one_user(uid_t uid) {
    unsigned long overflow = 65534, first, outside, count;
    FILE* f = fopen("/proc/sys/kernel/overflowuid", "re");
    if (f) {
        if (fscanf(f, "%lu", &overflow) != 1) overflow = uid;
        fclose(f);
    }
    if (uid != overflow) return 1;
    /* With a number for every user, it's an ordinary one. */
    f = fopen("/proc/self/uid_map", "re");
    if (!f) return 0;
    int all = fscanf(f, "%lu %lu %lu", &first, &outside, &count) == 3 && first == 0 && outside == 0 && count == 4294967295ul;
    fclose(f);
    return all;
}
#endif

static cx_i32 local_peer_os(net_slot* s, cx_u32* process) {
#ifdef __APPLE__
    uid_t uid;
    gid_t gid;
    if (getpeereid(s->fd, &uid, &gid) != 0) {
        fail_os();
        return -1;
    }
    pid_t pid = 0;
    socklen_t len = sizeof pid;
    if (getsockopt(s->fd, SOL_LOCAL, LOCAL_PEERPID, &pid, &len) == 0) *process = (cx_u32)pid;
    return uid == geteuid();
#else
    struct ucred who;
    socklen_t len = sizeof who;
    if (getsockopt(s->fd, SOL_SOCKET, SO_PEERCRED, &who, &len) != 0) {
        fail_os();
        return -1;
    }
    *process = (cx_u32)who.pid;
    return who.uid == geteuid() && is_one_user(who.uid);
#endif
}
#endif

static int is_local(const net_slot* s) {
#ifdef _WIN32
    return s->pipe || s->family == AF_UNIX;
#else
    struct sockaddr_storage at;
    socklen_t len = sizeof at;
    return getsockname(s->fd, (struct sockaddr*)&at, &len) == 0 && at.ss_family == AF_UNIX;
#endif
}

cx_i32 cx_net_local_peer(cx_u64 h, cx_u32 id, cx_u32* process) {
    net* n = net_enter(h);
    net_slot* s = conn_of(n, id);
    cx_i32 r = -1;
    *process = 0;
    if (!s || s->state != CONN_OPEN || !is_local(s)) net_fail(ERR_ADDRESS, 0);
    else r = local_peer_os(s, process);
    net_leave(n);
    return r;
}

cx_i32 cx_net_listen(cx_u64 h, const cx_u8* host, cx_usize len, cx_u16 port) {
    net* n = net_enter(h);
    cx_i32 bound = net_listen(n, host, len, port, NULL);
    net_leave(n);
    return bound;
}

/* Listens as `cx_net_listen` does, and each connection accepted is the server's side of a TLS
 * one with `cert`, offering the ALPN protocols `alpn`. */
cx_i32 cx_net_listen_tls(cx_u64 h, const cx_u8* host, cx_usize len, cx_u16 port, cx_u64 cert, const cx_u8* alpn,
                         cx_usize alpn_len) {
    net* n = net_enter(h);
    net_slot* l = NULL;
    cx_i32 bound = net_listen(n, host, len, port, &l);
    if (bound >= 0) {
        l->tls_cert = (void*)(uintptr_t)cert;
        if (alpn_len) {
            l->alpn = malloc(alpn_len);
            if (!l->alpn) net_out_of_memory();
            memcpy(l->alpn, alpn, alpn_len);
            l->alpn_len = alpn_len;
        }
    }
    net_leave(n);
    return bound;
}

/* Starts the server's side of TLS on an open connection that has none, with nothing queued from a
 * file: what arrived and wasn't read is the start of the client's. What was written before goes
 * first, as it is. 0 if it can't. */
cx_bool cx_net_start_tls(cx_u64 h, cx_u32 id, cx_u64 cert, const cx_u8* alpn, cx_usize alpn_len) {
    net* n = net_enter(h);
    net_slot* s = conn_of(n, id);
    cx_bool ok = s && !s->tls && s->state == CONN_OPEN && !s->has_file && !s->waiting;
    if (ok) {
        tls_begin(s, (void*)(uintptr_t)cert, alpn, alpn_len);
        if (buf_live(&s->in)) {
            net_buf raw = s->in;
            memset(&s->in, 0, sizeof s->in);
            tls_arrived(n, s, raw.p + raw.at, buf_live(&raw));
            buf_free(&raw);
        }
    }
    net_leave(n);
    return ok;
}

/* The ALPN protocol a TLS connection's client and server agreed on, into `out`, which has room for
 * 255 bytes: how many bytes it is, 0 for none. */
cx_usize cx_net_tls_protocol(cx_u64 h, cx_u32 id, cx_u8* out) {
    net* n = net_enter(h);
    net_slot* s = conn_of(n, id);
    cx_usize len = 0;
    if (s && s->tls) {
        const cx_u8* name;
        len = s->tls_ops->protocol(s->tls, &name);
        if (len) memcpy(out, name, len);
    }
    net_leave(n);
    return len;
}

cx_u32 cx_net_connect(cx_u64 h, const cx_u8* host, cx_usize len, cx_u16 port) {
    net* n = net_enter(h);
    cx_u32 id = net_connect(n, host, len, port);
    net_leave(n);
    return id;
}

/* A local socket's name, as a NUL-terminated copy, or NULL if it can't be one: 1 to 100 letters,
 * digits, '.', '-' and '_', or on Linux and macOS a path with a '/' in it. */
static char* local_name(const cx_u8* p, cx_usize n) {
    if (n == 0 || n > 200) return NULL;
    int path = 0;
    for (cx_usize i = 0; i < n; i++) {
        if (p[i] == '/') path = 1;
#ifdef _WIN32
        if (p[i] == '\\' || p[i] == ':') path = 1;
#endif
        if (p[i] == 0) return NULL;
    }
    for (cx_usize i = 0; i < n && !path; i++) {
        cx_u8 c = p[i];
        if (!((c >= 'a' && c <= 'z') || (c >= 'A' && c <= 'Z') || (c >= '0' && c <= '9') || c == '.' || c == '-' || c == '_')) return NULL;
    }
    if (!path && n > 100) return NULL;
    char* s = malloc(n + 1);
    if (!s) net_out_of_memory();
    memcpy(s, p, n);
    s[n] = 0;
    return s;
}

/* Listens on the local socket `name` (CLX-480), letting the confinements named in `allow`, one to
 * a line, connect. 0, or -1 with the error set. */
cx_i32 cx_net_listen_local(cx_u64 h, const cx_u8* name, cx_usize len, const cx_u8* allow, cx_usize allow_len) {
    net* n = net_enter(h);
    char* nm = local_name(name, len);
    char* al = malloc(allow_len + 1);
    if (!al) net_out_of_memory();
    memcpy(al, allow, allow_len);
    al[allow_len] = 0;
    cx_i32 r = -1;
    if (!nm) net_fail(ERR_ADDRESS, 0);
#ifdef _WIN32
    else if (!net_start()) net_fail(ERR_OTHER, WSAGetLastError());
#endif
    else r = listen_local_os(n, nm, al);
    free(nm);
    free(al);
    net_leave(n);
    return r;
}

/* Connects to the local socket `name`: a poll reports Connected, as for TCP. NET_NONE, with the
 * error set, if nothing listens there. */
cx_u32 cx_net_connect_local(cx_u64 h, const cx_u8* name, cx_usize len) {
    net* n = net_enter(h);
    char* nm = local_name(name, len);
    cx_u32 id = NET_NONE;
    if (!nm) net_fail(ERR_ADDRESS, 0);
    else id = connect_local_os(n, nm);
    free(nm);
    net_leave(n);
    return id;
}

/* UDP (CLX-412). */

static net_slot* udp_of(net* n, cx_u32 id) {
    cx_u32 index = id & (((cx_u32)1 << NET_INDEX_BITS) - 1);
    if (index >= n->nslots) return NULL;
    net_slot* s = n->slots[index];
    if (s->kind != SLOT_UDP || s->gen != (cx_u8)(id >> NET_INDEX_BITS) || s->reported) return NULL;
    return s;
}

static net_sock udp_socket(int family) {
#ifdef _WIN32
    return WSASocketW(family, SOCK_DGRAM, IPPROTO_UDP, NULL, 0, WSA_FLAG_OVERLAPPED);
#elif defined(__APPLE__)
    return own_socket(socket(family, SOCK_DGRAM, IPPROTO_UDP));
#else
    return socket(family, SOCK_DGRAM | SOCK_NONBLOCK | SOCK_CLOEXEC, IPPROTO_UDP);
#endif
}

#ifdef _WIN32
#define NET_BAD_SOCK INVALID_SOCKET
#define close_sock closesocket
#ifndef SIO_UDP_CONNRESET
#define SIO_UDP_CONNRESET _WSAIOW(IOC_VENDOR, 12)
#endif
#ifndef SIO_UDP_NETRESET
#define SIO_UDP_NETRESET _WSAIOW(IOC_VENDOR, 15)
#endif
#else
#define NET_BAD_SOCK (-1)
#define close_sock close
#endif

/* Opens a UDP socket bound to `host` and `port`, the system's choice of port if it's 0. An empty
 * host is every address, IPv4 and IPv6, with one socket that takes both, or IPv4 alone where the
 * machine has no IPv6. An IPv6 address, such as `::`, is IPv6 alone. With `reuse`, other sockets
 * that ask for it can bind the same port, as each program with an mDNS responder does on 5353,
 * and each gets the multicast datagrams sent to it. */
static cx_u32 udp_open(net* n, const cx_u8* host, cx_usize len, cx_u16 port, int reuse) {
    struct addrinfo* a = resolve(host, len, port, 1, 1);
    if (!a) return NET_NONE;
    const struct addrinfo* b = listen_addr(a, len == 0);
    net_sock fd = udp_socket(b->ai_family);
    if (fd == NET_BAD_SOCK && b != a) {
        b = a;
        fd = udp_socket(b->ai_family);
    }
    if (fd == NET_BAD_SOCK) {
        fail_os();
        freeaddrinfo(a);
        return NET_NONE;
    }
    int family = b->ai_family;
    int v6only = family == AF_INET6 && len != 0;
    int yes = 1, flag = v6only;
#ifdef _WIN32
    BOOL win_yes = TRUE;
    setsockopt(fd, SOL_SOCKET, reuse ? SO_REUSEADDR : SO_EXCLUSIVEADDRUSE, (const char*)&win_yes, sizeof win_yes);
    /* Nonblocking, so a send the socket has no room for comes back at once and waits in `out`, while
     * receives stay overlapped. An ICMP unreachable that a datagram sent brings would end the next
     * receive with an error, which these turn off. */
    u_long nonblocking = 1;
    ioctlsocket(fd, FIONBIO, &nonblocking);
    BOOL off = FALSE;
    DWORD got;
    WSAIoctl(fd, SIO_UDP_CONNRESET, &off, sizeof off, NULL, 0, &got, NULL, NULL);
    WSAIoctl(fd, SIO_UDP_NETRESET, &off, sizeof off, NULL, 0, &got, NULL, NULL);
#else
    if (reuse) {
        setsockopt(fd, SOL_SOCKET, SO_REUSEADDR, &yes, sizeof yes);
#ifdef __APPLE__
        /* macOS shares a port between sockets only with this as well, as mDNSResponder's has it. */
        setsockopt(fd, SOL_SOCKET, SO_REUSEPORT, &yes, sizeof yes);
#endif
    }
#endif
    (void)yes;
    if (family == AF_INET6) setsockopt(fd, IPPROTO_IPV6, IPV6_V6ONLY, (const char*)&flag, sizeof flag);
    /* Room for the biggest datagram, and for a burst of them: macOS sends none bigger than the
     * socket's send buffer, 9216 bytes to start with, and Windows starts with 64 KiB each way. */
    int room = 256 * 1024;
    int names[2] = {SO_SNDBUF, SO_RCVBUF};
    for (int i = 0; i < 2; i++) {
        int have = 0;
        net_socklen have_len = sizeof have;
        if (getsockopt(fd, SOL_SOCKET, names[i], (char*)&have, &have_len) != 0 || have < room) {
            setsockopt(fd, SOL_SOCKET, names[i], (const char*)&room, sizeof room);
        }
    }
#if defined(__linux__)
    /* Linux gives a socket the datagrams of every group any socket on the machine joined, unless
     * it's told not to; other systems give it only its own groups'. */
    int none = 0;
#ifndef IP_MULTICAST_ALL
#define IP_MULTICAST_ALL 49
#endif
#ifndef IPV6_MULTICAST_ALL
#define IPV6_MULTICAST_ALL 29
#endif
    if (family == AF_INET || !v6only) setsockopt(fd, IPPROTO_IP, IP_MULTICAST_ALL, &none, sizeof none);
    if (family == AF_INET6) setsockopt(fd, IPPROTO_IPV6, IPV6_MULTICAST_ALL, &none, sizeof none);
#endif
    if (bind(fd, b->ai_addr, (net_socklen)b->ai_addrlen) != 0) {
        fail_os();
        close_sock(fd);
        freeaddrinfo(a);
        return NET_NONE;
    }
    freeaddrinfo(a);
    net_slot* s = new_slot(n, SLOT_UDP);
    if (!s) {
        net_fail(ERR_OTHER, 0);
        close_sock(fd);
        return NET_NONE;
    }
    SOCK_OF(s) = fd;
    s->ufamily = family;
    s->uv6only = family == AF_INET || v6only;
    s->state = CONN_OPEN;
#ifdef _WIN32
    s->ubuf = malloc(NET_UDP_MAX);
    if (!s->ubuf) net_out_of_memory();
    if (!CreateIoCompletionPort((HANDLE)fd, n->iocp, 0, 0)) {
        fail_os();
        closesocket(fd);
        s->s = INVALID_SOCKET;
        release_slot(n, s);
        return NET_NONE;
    }
    post_udp_recv(n, s);
#else
    if (watch(n, s, fd, 1) != 0) {
        fail_os();
        close(fd);
        s->fd = -1;
        release_slot(n, s);
        return NET_NONE;
    }
    s->writable = 1;
#endif
    return slot_id(s);
}

cx_u32 cx_net_udp_open(cx_u64 h, const cx_u8* host, cx_usize len, cx_u16 port, cx_bool reuse) {
    net* n = net_enter(h);
    cx_u32 id = udp_open(n, host, len, port, reuse);
    net_leave(n);
    return id;
}

/* The port the socket is bound to, or 0 once it's closed. */
cx_u16 cx_net_udp_port(cx_u64 h, cx_u32 id) {
    net* n = net_enter(h);
    net_slot* s = udp_of(n, id);
    cx_u16 port = 0;
    if (s) {
        struct sockaddr_storage at;
        net_socklen at_len = sizeof at;
        if (getsockname(SOCK_OF(s), (struct sockaddr*)&at, &at_len) == 0) port = local_port(&at);
    }
    net_leave(n);
    return port;
}

/* Sends `len` bytes to the address std.net gives, of `family`: at once, unless the socket has no
 * room, when it waits its turn. 0 if it went or waits, or -1 with the error. A socket that has
 * 1 MiB waiting already drops it, as a network would. */
static cx_i32 udp_send(net* n, net_slot* s, const cx_u8* p, cx_usize len, const cx_u8* to, cx_u32 family) {
    struct sockaddr_storage sa;
    net_socklen sa_len;
    if (!addr_in(to, family, s->ufamily, &sa, &sa_len)) {
        net_fail(ERR_ADDRESS, 0);
        return -1;
    }
#ifdef _WIN32
    int idle = !s->sending && !buf_live(&s->out);
#else
    int idle = s->writable && !buf_live(&s->out);
#endif
    if (idle) {
        udp_mif(s, s->mif_cur);
        for (;;) {
            if (sendto(SOCK_OF(s), (const char*)p, (int)len, 0, (struct sockaddr*)&sa, sa_len) >= 0) return 0;
#ifdef _WIN32
            if (WSAGetLastError() == WSAEWOULDBLOCK) break;
            if (WSAGetLastError() == WSAEINTR) continue;
#else
            if (udp_later(n, s, errno)) break;
            if (errno == EINTR) continue;
#endif
            fail_os();
            return -1;
        }
    }
    if (buf_live(&s->out) + UDP_OUT_HEAD + (size_t)sa_len + len > NET_UDP_KEEP) return 0;
    udp_queue(s, p, len, &sa, sa_len);
#ifdef _WIN32
    udp_send_queued(n, s);
#else
    (void)n;
#endif
    return 0;
}

cx_i32 cx_net_udp_send(cx_u64 h, cx_u32 id, const cx_u8* p, cx_usize len, const cx_u8* to, cx_u32 family) {
    net* n = net_enter(h);
    net_slot* s = udp_of(n, id);
    cx_i32 r = -1;
    if (!s) net_fail(ERR_OTHER, 0);
    else r = udp_send(n, s, p, len, to, family);
    net_leave(n);
    return r;
}

/* The length of the next datagram waiting on the socket, or -1 if there's none. */
cx_i64 cx_net_udp_size(cx_u64 h, cx_u32 id) {
    net* n = net_enter(h);
    net_slot* s = udp_of(n, id);
    cx_i64 k = -1;
    if (s && buf_live(&s->in) >= UDP_HEAD) {
        cx_u32 l;
        memcpy(&l, s->in.p + s->in.at, 4);
        k = l;
    }
    net_leave(n);
    return k;
}

/* Takes the next datagram: its bytes to `to`, which has room for them, and where it came from to
 * `from`, 22 bytes, as `addr_parts` writes it. Its family, or 0 if there was none. */
cx_u32 cx_net_udp_take(cx_u64 h, cx_u32 id, cx_u8* to, cx_u8* from) {
    net* n = net_enter(h);
    net_slot* s = udp_of(n, id);
    cx_u32 family = 0;
    if (s && buf_live(&s->in) >= UDP_HEAD) {
        const cx_u8* at = s->in.p + s->in.at;
        cx_u32 l;
        memcpy(&l, at, 4);
        family = at[4];
        memcpy(from, at + 5, 22);
        if (l) memcpy(to, at + UDP_HEAD, l);
        s->in.at += UDP_HEAD + l;
        if (s->in.at >= s->in.len) s->in.at = s->in.len = 0;
        else buf_compact(&s->in);
    }
    net_leave(n);
    return family;
}

/* Joins, or leaves, the multicast group whose address std.net gives, of `family`, on the
 * interface with that index, or the system's choice if it's 0. 1 if it could. An IPv4 group's
 * interface is named by its index as an address in 0.0.0.0/8 on Windows, and by the index itself
 * elsewhere. */
static int udp_join(net_slot* s, const cx_u8* group, cx_u32 family, cx_u32 index, int leave) {
    net_sock fd = SOCK_OF(s);
    if (family == 6) {
        if (s->ufamily != AF_INET6) {
            net_fail(ERR_ADDRESS, 0);
            return 0;
        }
        struct ipv6_mreq m;
        memset(&m, 0, sizeof m);
        memcpy(&m.ipv6mr_multiaddr, group, 16);
        m.ipv6mr_interface = index;
        if (setsockopt(fd, IPPROTO_IPV6, leave ? IPV6_LEAVE_GROUP : IPV6_JOIN_GROUP, (const char*)&m, sizeof m) != 0) {
            fail_os();
            return 0;
        }
        return 1;
    }
    if (family != 4 || (s->ufamily == AF_INET6 && s->uv6only)) {
        net_fail(ERR_ADDRESS, 0);
        return 0;
    }
    int r;
#ifdef _WIN32
    struct ip_mreq m;
    memset(&m, 0, sizeof m);
    memcpy(&m.imr_multiaddr, group, 4);
    m.imr_interface.s_addr = htonl(index);
    r = setsockopt(fd, IPPROTO_IP, leave ? IP_DROP_MEMBERSHIP : IP_ADD_MEMBERSHIP, (const char*)&m, sizeof m);
#elif defined(__APPLE__)
    if (index == 0) {
        /* MCAST_JOIN_GROUP refuses interface 0 there, as FreeBSD's does; this one lets the routes
         * choose it. */
        struct ip_mreq m;
        memset(&m, 0, sizeof m);
        memcpy(&m.imr_multiaddr, group, 4);
        m.imr_interface.s_addr = htonl(INADDR_ANY);
        r = setsockopt(fd, IPPROTO_IP, leave ? IP_DROP_MEMBERSHIP : IP_ADD_MEMBERSHIP, &m, sizeof m);
    } else {
        struct group_req g;
        memset(&g, 0, sizeof g);
        g.gr_interface = index;
        struct sockaddr_in* ga = (struct sockaddr_in*)&g.gr_group;
        ga->sin_family = AF_INET;
        ga->sin_len = sizeof *ga;
        memcpy(&ga->sin_addr, group, 4);
        r = setsockopt(fd, IPPROTO_IP, leave ? MCAST_LEAVE_GROUP : MCAST_JOIN_GROUP, &g, sizeof g);
    }
#else
    struct ip_mreqn m;
    memset(&m, 0, sizeof m);
    memcpy(&m.imr_multiaddr, group, 4);
    m.imr_ifindex = (int)index;
    r = setsockopt(fd, IPPROTO_IP, leave ? IP_DROP_MEMBERSHIP : IP_ADD_MEMBERSHIP, &m, sizeof m);
#endif
    if (r != 0) {
        fail_os();
        return 0;
    }
    return 1;
}

cx_bool cx_net_udp_join(cx_u64 h, cx_u32 id, const cx_u8* group, cx_u32 family, cx_u32 index, cx_bool leave) {
    net* n = net_enter(h);
    net_slot* s = udp_of(n, id);
    int ok = 0;
    if (!s) net_fail(ERR_OTHER, 0);
    else ok = udp_join(s, group, family, index, leave);
    net_leave(n);
    return ok != 0;
}

enum { UDP_MULTICAST_HOPS = 1, UDP_MULTICAST_LOOP, UDP_HOPS, UDP_BROADCAST, UDP_MULTICAST_IF };

/* Sets an option, for IPv4 and for IPv6 as the socket has them: 1 if it could. */
static int udp_option(net_slot* s, cx_u32 which, cx_u32 value) {
    net_sock fd = SOCK_OF(s);
    int v6 = s->ufamily == AF_INET6, v4 = !v6 || !s->uv6only;
    int ok6 = 1, ok4 = 1;
    if (which == UDP_MULTICAST_IF) {
        if (!set_mif(fd, s->ufamily, s->uv6only, value)) {
            fail_os();
            return 0;
        }
        s->mif_cur = s->mif_set = value;
        return 1;
    }
    if (which == UDP_BROADCAST) {
        int b = value != 0;
        ok4 = setsockopt(fd, SOL_SOCKET, SO_BROADCAST, (const char*)&b, sizeof b) == 0;
    } else if (which == UDP_HOPS) {
        int hops = (int)value;
        if (v6) ok6 = setsockopt(fd, IPPROTO_IPV6, IPV6_UNICAST_HOPS, (const char*)&hops, sizeof hops) == 0;
        if (v4) ok4 = setsockopt(fd, IPPROTO_IP, IP_TTL, (const char*)&hops, sizeof hops) == 0 || v6;
    } else {
        int six = (int)value;
        int name6 = which == UDP_MULTICAST_HOPS ? IPV6_MULTICAST_HOPS : IPV6_MULTICAST_LOOP;
        int name4 = which == UDP_MULTICAST_HOPS ? IP_MULTICAST_TTL : IP_MULTICAST_LOOP;
        if (v6) ok6 = setsockopt(fd, IPPROTO_IPV6, name6, (const char*)&six, sizeof six) == 0;
        if (v4) {
#if defined(__APPLE__)
            /* macOS takes these two IPv4 options as a byte. */
            unsigned char four = (unsigned char)value;
#elif defined(_WIN32)
            DWORD four = value;
#else
            int four = (int)value;
#endif
            /* On a socket for both families, the IPv4 one is the system's to refuse. */
            ok4 = setsockopt(fd, IPPROTO_IP, name4, (const char*)&four, sizeof four) == 0 || v6;
        }
    }
    if (!ok6 || !ok4) {
        fail_os();
        return 0;
    }
    return 1;
}

cx_bool cx_net_udp_option(cx_u64 h, cx_u32 id, cx_u32 which, cx_u32 value) {
    net* n = net_enter(h);
    net_slot* s = udp_of(n, id);
    int ok = 0;
    if (!s) net_fail(ERR_OTHER, 0);
    else ok = udp_option(s, which, value);
    net_leave(n);
    return ok != 0;
}

/* Closes the socket. What waited to be sent is dropped, and so is what arrived. Its slot is freed
 * at the next poll, or, on Windows, once the system gives back what it holds. */
void cx_net_udp_close(cx_u64 h, cx_u32 id) {
    net* n = net_enter(h);
    net_slot* s = udp_of(n, id);
    if (s) {
        s->state = CONN_CLOSED;
        s->reported = 1;
        if (SOCK_OF(s) != NET_BAD_SOCK) close_sock(SOCK_OF(s));
        SOCK_OF(s) = NET_BAD_SOCK;
        s->in.at = s->in.len = 0;
        s->out.at = s->out.len = 0;
        n->retiring = net_grow(n->retiring, &n->retiring_cap, n->nretiring + 1, sizeof(cx_u32));
        n->retiring[n->nretiring++] = s->index;
    }
    net_leave(n);
}

/* The machine's network interfaces, for std.net's `interfaces`, put together by the first call,
 * on the thread that asks, and copied out by the second. Each is its index, 4 bytes big-endian,
 * flags (1 up, 2 loopback, 4 multicast), its name's length, 2 bytes, the name in UTF-8, how many
 * addresses it has, 2 bytes, and each address: its family, 4 or 6, 22 bytes as `addr_parts` writes
 * them, and its prefix length. */
static _Thread_local net_buf if_list;

static void if_put16(cx_u16 v) {
    cx_u8 b[2] = {(cx_u8)(v >> 8), (cx_u8)v};
    buf_append(&if_list, b, 2);
}

static void if_start(cx_u32 index, int flags, const char* name, size_t name_len) {
    cx_u8 b[5] = {(cx_u8)(index >> 24), (cx_u8)(index >> 16), (cx_u8)(index >> 8), (cx_u8)index, (cx_u8)flags};
    buf_append(&if_list, b, 5);
    if (name_len > 0xFFFF) name_len = 0xFFFF;
    if_put16((cx_u16)name_len);
    buf_append(&if_list, (const cx_u8*)name, name_len);
}

static void if_address(const struct sockaddr* sa, int prefix) {
    struct sockaddr_storage st;
    memset(&st, 0, sizeof st);
    memcpy(&st, sa, sa->sa_family == AF_INET6 ? sizeof(struct sockaddr_in6) : sizeof(struct sockaddr_in));
    cx_u8 b[24];
    b[0] = (cx_u8)addr_parts(&st, b + 1);
#ifdef __APPLE__
    /* macOS keeps a link-local address's scope in its third and fourth bytes too. */
    if (b[0] == 6 && b[1] == 0xFE && (b[2] & 0xC0) == 0x80) b[3] = b[4] = 0;
#endif
    b[23] = (cx_u8)prefix;
    buf_append(&if_list, b, 24);
}

#ifndef _WIN32
/* How many bits a netmask has set. */
static int mask_bits(const struct sockaddr* m) {
    if (!m) return 0;
    const cx_u8* p;
    int len;
    if (m->sa_family == AF_INET6) {
        p = (const cx_u8*)&((const struct sockaddr_in6*)m)->sin6_addr;
        len = 16;
    } else {
        p = (const cx_u8*)&((const struct sockaddr_in*)m)->sin_addr;
        len = 4;
    }
    int bits = 0;
    for (int i = 0; i < len; i++) {
        for (cx_u8 b = p[i]; b; b <<= 1) bits++;
    }
    return bits;
}
#endif

/* The length of the list, or -1 with the error. */
cx_i64 cx_net_interfaces(void) {
    net_check_thread();
    if_list.at = if_list.len = 0;
#ifdef _WIN32
    if (!net_start()) {
        net_fail(ERR_OTHER, WSAGetLastError());
        return -1;
    }
    ULONG size = 16384;
    IP_ADAPTER_ADDRESSES* list = NULL;
    ULONG r = ERROR_BUFFER_OVERFLOW;
    for (int tries = 0; tries < 4 && r == ERROR_BUFFER_OVERFLOW; tries++) {
        free(list);
        list = malloc(size);
        if (!list) net_out_of_memory();
        r = GetAdaptersAddresses(AF_UNSPEC, GAA_FLAG_SKIP_ANYCAST | GAA_FLAG_SKIP_MULTICAST | GAA_FLAG_SKIP_DNS_SERVER,
                                 NULL, list, &size);
    }
    if (r != NO_ERROR) {
        free(list);
        net_fail(ERR_OTHER, (cx_i32)r);
        return -1;
    }
    for (IP_ADAPTER_ADDRESSES* a = list; a; a = a->Next) {
        char name[512];
        int name_len = WideCharToMultiByte(CP_UTF8, 0, a->FriendlyName, -1, name, sizeof name, NULL, NULL);
        name_len = name_len > 0 ? name_len - 1 : 0;
        int flags = (a->OperStatus == IfOperStatusUp ? 1 : 0) | (a->IfType == IF_TYPE_SOFTWARE_LOOPBACK ? 2 : 0) |
                    ((a->Flags & IP_ADAPTER_NO_MULTICAST) ? 0 : 4);
        if_start(a->IfIndex ? a->IfIndex : a->Ipv6IfIndex, flags, name, (size_t)name_len);
        cx_u16 count = 0;
        for (IP_ADAPTER_UNICAST_ADDRESS* u = a->FirstUnicastAddress; u; u = u->Next) {
            int f = u->Address.lpSockaddr->sa_family;
            if ((f == AF_INET || f == AF_INET6) && count < 0xFFFF) count++;
        }
        if_put16(count);
        cx_u16 put = 0;
        for (IP_ADAPTER_UNICAST_ADDRESS* u = a->FirstUnicastAddress; u && put < count; u = u->Next) {
            int f = u->Address.lpSockaddr->sa_family;
            if (f != AF_INET && f != AF_INET6) continue;
            if_address(u->Address.lpSockaddr, u->OnLinkPrefixLength);
            put++;
        }
    }
    free(list);
#else
    struct ifaddrs* all = NULL;
    if (getifaddrs(&all) != 0) {
        fail_os();
        return -1;
    }
    /* getifaddrs gives an entry for each address, so each interface's are gathered under the first
     * entry with its name. */
    for (struct ifaddrs* i = all; i; i = i->ifa_next) {
        int first = 1;
        for (struct ifaddrs* j = all; j != i; j = j->ifa_next) {
            if (strcmp(j->ifa_name, i->ifa_name) == 0) {
                first = 0;
                break;
            }
        }
        if (!first) continue;
        unsigned flags = (unsigned)i->ifa_flags;
        int f = ((flags & IFF_UP) && (flags & IFF_RUNNING) ? 1 : 0) | ((flags & IFF_LOOPBACK) ? 2 : 0) | ((flags & IFF_MULTICAST) ? 4 : 0);
        if_start(if_nametoindex(i->ifa_name), f, i->ifa_name, strlen(i->ifa_name));
        cx_u16 count = 0;
        for (struct ifaddrs* j = i; j; j = j->ifa_next) {
            if (strcmp(j->ifa_name, i->ifa_name) != 0 || !j->ifa_addr) continue;
            int fam = j->ifa_addr->sa_family;
            if ((fam == AF_INET || fam == AF_INET6) && count < 0xFFFF) count++;
        }
        if_put16(count);
        cx_u16 put = 0;
        for (struct ifaddrs* j = i; j && put < count; j = j->ifa_next) {
            if (strcmp(j->ifa_name, i->ifa_name) != 0 || !j->ifa_addr) continue;
            int fam = j->ifa_addr->sa_family;
            if (fam != AF_INET && fam != AF_INET6) continue;
            if_address(j->ifa_addr, mask_bits(j->ifa_netmask));
            put++;
        }
    }
    freeifaddrs(all);
#endif
    return (cx_i64)if_list.len;
}

void cx_net_interfaces_copy(cx_u8* to) {
    if (if_list.len) memcpy(to, if_list.p, if_list.len);
    buf_free(&if_list);
}

/* The machine's name, as Python's `socket.gethostname()` gives it, into `to`, which has room for
 * `cap` bytes: its length, or 0 if the system wouldn't say. */
cx_usize cx_net_host_name(cx_u8* to, cx_usize cap) {
    char name[256];
    memset(name, 0, sizeof name);
#ifdef _WIN32
    if (!net_start()) return 0;
#endif
    if (gethostname(name, (int)sizeof name - 1) != 0) return 0;
    size_t len = strlen(name);
    if (len > cap) len = cap;
    memcpy(to, name, len);
    return len;
}

/* The addresses a host name leads to (CLX-497), each once, in the order getaddrinfo gives them for
 * TCP: for each its family, 4 or 6, then 22 bytes as `addr_parts` writes them, the port 0. */
static _Thread_local net_buf looked_up;

/* Looks `host`, which isn't NUL-terminated, up: the length of the list, or -1 with the error. An
 * address is itself, without asking a name server. */
cx_i64 cx_net_resolve(const cx_u8* host, cx_usize len) {
    net_check_thread();
    looked_up.at = looked_up.len = 0;
#ifdef _WIN32
    if (!net_start()) {
        net_fail(ERR_OTHER, WSAGetLastError());
        return -1;
    }
#endif
    if (len == 0) {
        net_fail(ERR_ADDRESS, 0);
        return -1;
    }
    struct addrinfo* found = resolve(host, len, 0, 0, 0);
    if (!found) return -1;
    for (struct addrinfo* a = found; a; a = a->ai_next) {
        if (!a->ai_addr || (a->ai_family != AF_INET && a->ai_family != AF_INET6)) continue;
        struct sockaddr_storage st;
        memset(&st, 0, sizeof st);
        memcpy(&st, a->ai_addr, a->ai_family == AF_INET6 ? sizeof(struct sockaddr_in6) : sizeof(struct sockaddr_in));
        cx_u8 b[23];
        b[0] = (cx_u8)addr_parts(&st, b + 1);
        if (b[0] == 0) continue;
        int seen = 0;
        for (size_t at = 0; at + 23 <= looked_up.len && !seen; at += 23) {
            if (memcmp(looked_up.p + at, b, 23) == 0) seen = 1;
        }
        if (!seen) buf_append(&looked_up, b, 23);
    }
    freeaddrinfo(found);
    if (looked_up.len == 0) {
        net_fail(ERR_ADDRESS, 0);
        return -1;
    }
    return (cx_i64)looked_up.len;
}

void cx_net_resolve_copy(cx_u8* to) {
    if (looked_up.len) memcpy(to, looked_up.p, looked_up.len);
    buf_free(&looked_up);
}

/* --- Sockets handed to another process (CLX-527) ---------------------------------------------
 *
 * A server that restarts into a new program hands it its listening socket and its connections,
 * which a child it starts inherits (std.process's `Command.pass`), and the child takes each into a
 * poller of its own. Nothing is read or written in the meantime, so the stream goes on where it
 * was. A socket is a file descriptor on Linux and macOS. Windows' sockets can only cross to
 * another process through WSADuplicateSocket, and its named pipes not at all, so none of this is
 * there: each call fails as the system would at something it doesn't do. Within the process a
 * connection's socket can be let go on Windows too, for std.net.tls to go on with. */

#ifdef _WIN32

cx_i64 cx_net_socket(cx_u64 h, cx_u32 id) {
    (void)h, (void)id;
    return -1;
}

cx_i64 cx_net_listen_socket(cx_u64 h, cx_u16 port) {
    (void)h, (void)port;
    return -1;
}

cx_u32 cx_net_adopt(cx_u64 h, cx_i64 fd) {
    (void)h, (void)fd;
    net_fail(ERR_OTHER, ERROR_NOT_SUPPORTED);
    return NET_NONE;
}

cx_i32 cx_net_adopt_listener(cx_u64 h, cx_i64 fd) {
    (void)h, (void)fd;
    net_fail(ERR_OTHER, ERROR_NOT_SUPPORTED);
    return -1;
}

cx_u32 cx_net_pair(cx_u64 h, cx_i64* other) {
    (void)h;
    *other = -1;
    net_fail(ERR_OTHER, ERROR_NOT_SUPPORTED);
    return NET_NONE;
}

cx_bool cx_net_stop_listening(cx_u64 h, cx_u16 port) {
    (void)h, (void)port;
    return 0;
}

void cx_net_close_socket(cx_i64 fd) { closesocket((SOCKET)fd); }

/* The socket out of the port's hands: the system returns the receive it holds, which can have got
 * something first, and then no operation is left. The port still has the socket, as nothing takes
 * one out of it, but it only hears of operations with an OVERLAPPED, and whoever has the socket now
 * makes none. */
static cx_i64 let_go_os(net* n, net_slot* s) {
    if (s->pipe) return -1;
    s->letting = 1;
    CancelIoEx((HANDLE)s->s, &s->rop.ov);
    while (s->pending) {
        OVERLAPPED_ENTRY entries[64];
        ULONG got = 0;
        if (!GetQueuedCompletionStatusEx(n->iocp, entries, 64, &got, INFINITE, FALSE)) break;
        for (ULONG i = 0; i < got; i++) {
            if (entries[i].lpOverlapped) completed(n, &entries[i]);
            else woke(n);
        }
    }
    s->letting = 0;
    if (s->state != CONN_OPEN) return -1;
    u_long waiting = 0;
    if (s->pending || buf_live(&s->in) || ioctlsocket(s->s, FIONREAD, &waiting) != 0 || waiting) {
        if (!s->receiving) post_recv(n, s);
        return -1;
    }
    SOCKET fd = s->s;
    s->s = INVALID_SOCKET;
    return (cx_i64)fd;
}

#else

/* The socket out of the epoll or kqueue, if nothing waits in it to be read and the other end is
 * still there. */
static cx_i64 let_go_os(net* n, net_slot* s) {
    cx_u8 b;
    ssize_t r;
    do r = recv(s->fd, &b, 1, MSG_PEEK);
    while (r < 0 && errno == EINTR);
    if (r >= 0 || (errno != EAGAIN && errno != EWOULDBLOCK)) return -1;
#ifdef __APPLE__
    struct kevent e[2];
    EV_SET(&e[0], s->fd, EVFILT_READ, EV_DELETE, 0, 0, NULL);
    EV_SET(&e[1], s->fd, EVFILT_WRITE, EV_DELETE, 0, 0, NULL);
    if (kevent(n->ep, e, 2, NULL, 0, NULL) != 0) return -1;
#else
    if (epoll_ctl(n->ep, EPOLL_CTL_DEL, s->fd, NULL) != 0) return -1;
#endif
    cx_i64 fd = s->fd;
    s->fd = -1;
    return fd;
}

/* The open connection's socket, or -1. It stays the poller's. */
cx_i64 cx_net_socket(cx_u64 h, cx_u32 id) {
    net* n = net_enter(h);
    net_slot* s = conn_of(n, id);
    cx_i64 fd = s && s->state == CONN_OPEN && !s->tls ? (cx_i64)s->fd : -1;
    if (fd >= 0) s->shared = 1;
    net_leave(n);
    return fd;
}

/* The port a listening socket is bound to, or -1 for a Unix socket's or one the system won't
 * say. */
static int listener_port(int fd) {
    struct sockaddr_storage at;
    socklen_t at_len = sizeof at;
    if (getsockname(fd, (struct sockaddr*)&at, &at_len) != 0) return -1;
    if (at.ss_family != AF_INET && at.ss_family != AF_INET6) return -1;
    return local_port(&at);
}

static net_slot* listener_on(net* n, cx_u16 port) {
    for (size_t i = 0; i < n->nslots; i++) {
        net_slot* s = n->slots[i];
        if (s->kind == SLOT_LISTENER && s->fd >= 0 && listener_port(s->fd) == port) return s;
    }
    return NULL;
}

/* The socket listening on `port`, or -1. It stays the poller's. */
cx_i64 cx_net_listen_socket(cx_u64 h, cx_u16 port) {
    net* n = net_enter(h);
    net_slot* l = listener_on(n, port);
    cx_i64 fd = l ? (cx_i64)l->fd : -1;
    net_leave(n);
    return fd;
}

/* The descriptor made nonblocking and close-on-exec, as this file's own sockets are, and on macOS
 * with SO_NOSIGPIPE. 0 if it isn't a socket of `type`, or can't be made so, with why. */
static int take_socket(cx_i64 fd, int type) {
    if (fd < 0 || fd > 0x7FFFFFFF) {
        net_fail(ERR_OTHER, EBADF);
        return 0;
    }
    int got = 0;
    socklen_t len = sizeof got;
    if (getsockopt((int)fd, SOL_SOCKET, SO_TYPE, &got, &len) != 0) {
        fail_os();
        return 0;
    }
    if (got != type) {
        net_fail(ERR_OTHER, ENOTSOCK);
        return 0;
    }
    int flags = fcntl((int)fd, F_GETFL);
    if (flags < 0 || fcntl((int)fd, F_SETFL, flags | O_NONBLOCK) != 0 || fcntl((int)fd, F_SETFD, FD_CLOEXEC) != 0) {
        fail_os();
        return 0;
    }
#ifdef __APPLE__
    int yes = 1;
    setsockopt((int)fd, SOL_SOCKET, SO_NOSIGPIPE, &yes, sizeof yes);
#endif
    return 1;
}

/* 1 if the socket is listening, 0 if it isn't, or -1, with why in errno, if the system won't
 * say. Linux says with SO_ACCEPTCONN. Apple's getsockopt has no SO_ACCEPTCONN, and fails at it
 * with ENOPROTOOPT, so on macOS it's the socket's options as proc_pidfdinfo reads them, TCP's
 * and Unix sockets' alike. iOS's SDK has no libproc, so there it's a TCP socket's state, and a
 * Unix socket can't be told: no other program hands one to an app there anyway. */
static int socket_listening(int fd) {
#if defined(__APPLE__) && defined(CX_IOS)
    struct tcp_connection_info tcp;
    socklen_t len = sizeof tcp;
    if (getsockopt(fd, IPPROTO_TCP, TCP_CONNECTION_INFO, &tcp, &len) != 0) return -1;
    return tcp.tcpi_state == TCPS_LISTEN;
#elif defined(__APPLE__)
    struct socket_fdinfo info;
    if (proc_pidfdinfo(getpid(), fd, PROC_PIDFDSOCKETINFO, &info, (int)sizeof info) != (int)sizeof info) return -1;
    return (info.psi.soi_options & SO_ACCEPTCONN) != 0;
#else
    int listening = 0;
    socklen_t len = sizeof listening;
    if (getsockopt(fd, SOL_SOCKET, SO_ACCEPTCONN, &listening, &len) != 0) return -1;
    return listening != 0;
#endif
}

/* A connected stream socket, TCP or Unix, taken in as a connection that's open: nothing is
 * reported of it but what arrives, which the next poll reports, bytes that were waiting too.
 * NET_NONE, with the socket left as it was, if it isn't one. */
cx_u32 cx_net_adopt(cx_u64 h, cx_i64 fd) {
    net* n = net_enter(h);
    cx_u32 id = NET_NONE;
    struct sockaddr_storage peer_at;
    socklen_t peer_len = sizeof peer_at;
    if (take_socket(fd, SOCK_STREAM)) {
        if (getpeername((int)fd, (struct sockaddr*)&peer_at, &peer_len) != 0) {
            fail_os();
        } else {
            net_slot* c = new_slot(n, SLOT_CONN);
            if (!c) {
                net_fail(ERR_OTHER, EMFILE);
            } else if (watch(n, c, (int)fd, 1) != 0) {
                fail_os();
                release_slot(n, c);
            } else {
                c->fd = (int)fd;
                opened(n, c);
                id = slot_id(c);
            }
        }
    }
    net_leave(n);
    return id;
}

/* A listening socket taken in: what it accepts is reported as `Accepted`, connections that were
 * waiting in its backlog too. Its port, 0 for a Unix socket's, or -1, with the socket left as it
 * was, if it isn't one that's listening. */
cx_i32 cx_net_adopt_listener(cx_u64 h, cx_i64 fd) {
    net* n = net_enter(h);
    cx_i32 port = -1;
    if (take_socket(fd, SOCK_STREAM)) {
        int listening = socket_listening((int)fd);
        if (listening < 0) {
            fail_os();
        } else if (!listening) {
            net_fail(ERR_OTHER, EINVAL);
        } else {
            net_slot* l = new_slot(n, SLOT_LISTENER);
            if (!l) {
                net_fail(ERR_OTHER, EMFILE);
            } else if (watch(n, l, (int)fd, 0) != 0) {
                fail_os();
                release_slot(n, l);
            } else {
                l->fd = (int)fd;
                int p = listener_port((int)fd);
                port = p < 0 ? 0 : p;
            }
        }
    }
    net_leave(n);
    return port;
}

/* Two Unix sockets connected to each other: one a connection of the poller's, and the other, in
 * `*other`, blocking and close-on-exec, for a child to inherit. */
cx_u32 cx_net_pair(cx_u64 h, cx_i64* other) {
    net* n = net_enter(h);
    cx_u32 id = NET_NONE;
    *other = -1;
    int fds[2];
#ifdef __APPLE__
    int made = socketpair(AF_UNIX, SOCK_STREAM, 0, fds) == 0;
    if (made) {
        if (own_socket(fds[0]) < 0) {
            close(fds[1]);
            made = 0;
        } else {
            fcntl(fds[1], F_SETFD, FD_CLOEXEC);
        }
    }
#else
    int made = socketpair(AF_UNIX, SOCK_STREAM | SOCK_CLOEXEC, 0, fds) == 0;
    if (made) fcntl(fds[0], F_SETFL, fcntl(fds[0], F_GETFL) | O_NONBLOCK);
#endif
    if (!made) {
        fail_os();
    } else {
        net_slot* c = new_slot(n, SLOT_CONN);
        if (!c || watch(n, c, fds[0], 1) != 0) {
            if (c) release_slot(n, c);
            fail_os();
            close(fds[0]);
            close(fds[1]);
        } else {
            c->fd = fds[0];
            opened(n, c);
            id = slot_id(c);
            *other = fds[1];
        }
    }
    net_leave(n);
    return id;
}

/* Stops listening on `port` here: the poller lets the socket go and closes its descriptor, which
 * another process that has it keeps listening on. 0 if it has none on that port. */
cx_bool cx_net_stop_listening(cx_u64 h, cx_u16 port) {
    net* n = net_enter(h);
    net_slot* l = listener_on(n, port);
    if (l) {
#ifdef __APPLE__
        struct kevent e;
        EV_SET(&e, l->fd, EVFILT_READ, EV_DELETE, 0, 0, NULL);
        kevent(n->ep, &e, 1, NULL, 0, NULL);
#else
        epoll_ctl(n->ep, EPOLL_CTL_DEL, l->fd, NULL);
#endif
        close(l->fd);
        l->fd = -1;
        release_slot(n, l);
    }
    net_leave(n);
    return l != NULL;
}

/* Closes a socket no poller holds, such as the end of a pair once a child has it. */
void cx_net_close_socket(cx_i64 fd) {
    if (fd >= 0 && fd <= 0x7FFFFFFF) close((int)fd);
}

#endif

/* An open connection's socket, which is the caller's from then on: the poller watches it no more,
 * reports nothing more of it and forgets the connection. -1, with everything as it was, if it isn't
 * open, has TLS, still has something of the program's to send, or has got something the program
 * hasn't read, so nothing is lost on the way or read by two. */
cx_i64 cx_net_let_go(cx_u64 h, cx_u32 id) {
    net* n = net_enter(h);
    net_slot* s = conn_of(n, id);
    cx_i64 fd = -1;
    if (s && s->state == CONN_OPEN && !s->tls && !s->has_file) {
        send_now(n, s);
        if (s->state == CONN_OPEN && !queued(s) && !buf_live(&s->in)) fd = let_go_os(n, s);
    }
    if (fd >= 0) {
        /* What a pump has noted of it for the next poll. */
        size_t kept = 0;
        for (size_t i = 0; i < n->nev; i += 2) {
            if (n->ev[i] != EV_WOKEN && n->ev[i + 1] == id) continue;
            n->ev[kept] = n->ev[i];
            n->ev[kept + 1] = n->ev[i + 1];
            kept += 2;
        }
        n->nev = kept;
        release_slot(n, s);
    }
    net_leave(n);
    return fd;
}

/* --- What a connection hasn't sent, listeners paused, and a poller freed (CLX-528) ------------ *
 *
 * A server handing its connections to another process takes what it queued on each and hasn't
 * given the system yet, to hand over with the socket, since the new process's cipher carries on
 * after those bytes. While it saves first, it stops accepting without closing the listener, so
 * connections that come wait in the system's backlog for whichever process listens next. */

static _Thread_local net_buf unsent_taken;

#ifdef _WIN32

cx_usize cx_net_unsent(cx_u64 h, cx_u32 id) {
    (void)h, (void)id;
    unsent_taken.len = unsent_taken.at = 0;
    return 0;
}

cx_bool cx_net_pause_listening(cx_u64 h, cx_u16 port) {
    (void)h, (void)port;
    return 0;
}

cx_bool cx_net_resume_listening(cx_u64 h, cx_u16 port) {
    (void)h, (void)port;
    return 0;
}

#else

/* `left` bytes of `file` from `at`, onto the end of `b`. 0 if the file couldn't be read. */
static int read_range(net_buf* b, int file, cx_u64 at, cx_u64 left) {
    while (left > 0) {
        size_t want = left > NET_RECV ? NET_RECV : (size_t)left;
        b->p = net_grow(b->p, &b->cap, b->len + want, 1);
        ssize_t r = pread(file, b->p + b->len, want, (off_t)at);
        if (r < 0 && errno == EINTR) continue;
        if (r <= 0) return 0;
        b->len += (size_t)r;
        at += (cx_u64)r;
        left -= (cx_u64)r;
    }
    return 1;
}

static void buf_take(net_buf* to, net_buf* from) {
    if (buf_live(from)) buf_append(to, from->p + from->at, buf_live(from));
    from->at = from->len = 0;
}

/* Takes everything queued on the connection that the system hasn't taken, in the order it would
 * go: what's written, then the file being sent, from where it is, and what was written after
 * it, then each file waiting with what was written after it. The files are read, and the
 * runtime's handles of them closed. Gives how many bytes, which cx_net_unsent_copy then copies.
 * A file that can't be read ends it there, as sending it would have closed the connection. */
cx_usize cx_net_unsent(cx_u64 h, cx_u32 id) {
    net* n = net_enter(h);
    unsent_taken.len = unsent_taken.at = 0;
    net_slot* s = conn_of(n, id);
    if (s && s->state != CONN_CLOSED && !s->tls) {
        int whole = 1;
        buf_take(&unsent_taken, &s->out);
        if (s->has_file) {
            whole = read_range(&unsent_taken, s->file, s->file_at, s->file_left);
            drop_file(s);
        }
        if (whole) buf_take(&unsent_taken, &s->after);
        while (whole && s->waiting) {
            net_wait* w = s->waiting;
            whole = read_range(&unsent_taken, w->file, w->at, w->left);
            if (whole) buf_take(&unsent_taken, &w->after);
            s->waiting = w->next;
            close_file(w->file);
            buf_free(&w->after);
            free(w);
        }
        drop_waiting(s);
        s->after.at = s->after.len = 0;
    }
    cx_usize got = unsent_taken.len;
    net_leave(n);
    return got;
}

/* Stops accepting on `port` without closing the listener: connections wait in the system's
 * backlog till `cx_net_resume_listening`, or for another process that has the socket. */
cx_bool cx_net_pause_listening(cx_u64 h, cx_u16 port) {
    net* n = net_enter(h);
    net_slot* l = listener_on(n, port);
    if (l) {
#ifdef __APPLE__
        struct kevent e;
        EV_SET(&e, l->fd, EVFILT_READ, EV_DELETE, 0, 0, NULL);
        kevent(n->ep, &e, 1, NULL, 0, NULL);
#else
        epoll_ctl(n->ep, EPOLL_CTL_DEL, l->fd, NULL);
#endif
    }
    net_leave(n);
    return l != NULL;
}

/* Accepts on `port` again: what waited in the backlog is reported at the next poll. */
cx_bool cx_net_resume_listening(cx_u64 h, cx_u16 port) {
    net* n = net_enter(h);
    net_slot* l = listener_on(n, port);
    int ok = 0;
    if (l) ok = watch(n, l, l->fd, 0) == 0 || errno == EEXIST;
    net_leave(n);
    return ok;
}

#endif

/* What cx_net_unsent took, into `to`. */
void cx_net_unsent_copy(cx_u8* to) {
    if (unsent_taken.len) memcpy(to, unsent_taken.p, unsent_taken.len);
    buf_free(&unsent_taken);
}

/* Closes every socket the poller holds, without sending what's queued, and frees what it kept.
 * The poller itself stays, marked freed, so a copy of the `Net` used after panics rather than
 * reaching freed memory. One a `Waker` or a signal may wake from another thread can't be freed:
 * the wake could reach a descriptor that's another file's by then. */
void cx_net_release(cx_u64 h) {
    net* n = net_enter(h);
    if (n->has_waker) {
        net_leave(n);
        cx_panic_text("std.net", "a `Net` with a `Waker`, or woken by signals, can't be freed: another thread could wake it after");
    }
    close_all(n);
    for (size_t i = 0; i < n->nslots; i++) {
        net_slot* s = n->slots[i];
        drop_file(s);
        drop_waiting(s);
        tls_drop(s);
        buf_free(&s->after);
        buf_free(&s->in);
        buf_free(&s->out);
#ifdef _WIN32
        buf_free(&s->fly);
        free(s->fbuf);
        free(s->ubuf);
#endif
        free(s);
    }
    free(n->slots);
    n->slots = NULL;
    n->nslots = n->slots_cap = 0;
    n->nfree = 0;
    n->nev = n->nout = n->nretiring = n->ndirty = 0;
    n->nlinger = 0;
    __atomic_store_n(&n->freed, 1, __ATOMIC_RELEASE);
    net_leave(n);
}

/* Why the last call that failed on this thread did: each thread has its own. */
cx_u32 cx_net_error_kind(void) { return net_err_kind; }
cx_i32 cx_net_error_code(void) { return net_err_code; }
