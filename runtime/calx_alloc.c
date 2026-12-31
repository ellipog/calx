/* The memory behind cx_alloc, cx_realloc and cx_free (D95).
 *
 * Every free says how big the block is, since the compiler always knows: a list frees `cap`
 * elements, a String `cap` bytes, a table what its mask gives. So a block has no header, and a
 * free never has to find out what an address belongs to.
 *
 * Small blocks, up to 32 KiB, come in 41 sizes: steps of 16 bytes up to 128 and one of 24, then
 * four steps for each doubling, so less than a fifth of a bigger block goes unused. One of 24 is
 * aligned to 8 bytes: a type that needs 16 has a size that's a multiple of 16, so it never asks
 * for one. Each thread keeps a list of free
 * blocks of each size, and takes from and gives to it with no lock. A thread that frees more than
 * it takes shares its list, about 64 KiB of blocks, as one batch, and a thread that runs out
 * takes one batch before it cuts new blocks, so memory freed by one thread goes back to the
 * threads that allocate. Taking a batch, not every block shared, keeps one thread from holding
 * them all while the others cut new ones: a server whose chunk workers allocated what its main
 * thread freed took 3.6 GB from the system for 0.4 GB of small blocks in use that way, and
 * 0.7 GB with batches.
 *
 * New blocks are cut from 64 KiB pages, each of one size, in a range of addresses reserved once,
 * so a block's page is where it is in the range. Since a page holds one size, every free block of
 * it that's shared is in that size's shared lists, and `trim` counts them there, with only that
 * size's lock held: a page whose every block is there leaves the lists and goes back to the
 * system, and then to whichever size needs a page next. So memory that held one size goes to
 * others, and to the system, as it's freed. A thread that takes a new page trims the size whose
 * shared lists hold the most, now and then, and an idle one every size, a step at a time, and a
 * program can trim every size at once when it's quiet.
 * A page with blocks still in use gives back each 4 KiB of it that holds only free blocks, and
 * those blocks leave the lists as holes, which count as free when the page's last block is.
 *
 * Bigger blocks come from the system, rounded to four sizes for each doubling, and a freed one
 * waits in a cache for the next block of its size or a little smaller, up to 256 MiB in all. The
 * Windows heap gives big freed blocks back to the system, so a table that grew and was freed would
 * fault on every page of the next one; from the cache, its pages are still there. A big block
 * that grows moves into a cached one big enough, leaving itself cached in its place, or grows
 * where it is, so the blocks it grew through don't pile up in the cache (CLX-264). A cached block
 * nothing takes for PURGE_MS gives its pages back to the system, keeping its addresses, and takes
 * them again when it's next taken: a block a loop frees and takes back keeps its pages, and one an
 * earlier phase of the program left, at a size nothing asks for now, stops counting as memory it
 * holds (CLX-318).
 *
 * Debug builds use malloc instead, with a header that holds each block's size, so a free with
 * the wrong size or a second free stops the program: either is a compiler bug. So do builds
 * with AddressSanitizer or CX_SYSTEM_ALLOC, so tools that watch malloc see every block. With
 * CALX_LEAKS=1, a debug build also keeps where each block was allocated, so a program that ends
 * with blocks still allocated can say where (CLX-261). */

#ifndef _WIN32
#define _GNU_SOURCE /* pthread_getattr_np, for a thread's stack */
#endif
#include "calx_rt.h"

#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#ifndef __has_feature
#define __has_feature(x) 0
#endif
#if defined(CX_DEBUG) || defined(CX_SYSTEM_ALLOC) || __has_feature(address_sanitizer) || defined(__SANITIZE_ADDRESS__)
#define CX_MALLOC 1
#endif

/* Blocks this big or bigger can't be asked for: no buffer is bigger than half the address space. */
#define TOO_BIG (((cx_usize)-1 >> 1) + 1)

#define SMALL_MAX 32768
#define CLASSES 41
#define LARGE_CLASSES 192

/* --- sizes ------------------------------------------------------------------------------ */

/* The size a request of `n` bytes is cut as, 1 to 32 KiB: 16, 24, then 32 to 128 in steps of 16,
 * then for each doubling from 2^b, four steps of 2^(b - 2). */
static inline unsigned small_class(cx_usize n) {
    if (n <= 128) return n ? (unsigned)((n - 1) >> 4) + (n > 24) : 0;
    unsigned b = 63u - (unsigned)__builtin_clzll((unsigned long long)(n - 1));
    return 9u + (b - 7u) * 4u + (unsigned)(((n - 1) >> (b - 2)) & 3);
}

static const cx_u32 sizes[CLASSES] = {
    16,   24,   32,   48,   64,   80,   96,    112,   128,   160,   192,   224,   256,   320,   384,
    448,  512,  640,  768,  896,  1024,  1280,  1536,  1792,  2048,  2560,  3072,  3584,  4096,
    5120, 6144, 7168, 8192, 10240, 12288, 14336, 16384, 20480, 24576, 28672, 32768,
};

static inline cx_usize class_size(unsigned c) { return sizes[c]; }

/* The same steps for blocks over 32 KiB, which are multiples of 8 KiB. */
static inline unsigned large_class(cx_usize n) {
    unsigned b = 63u - (unsigned)__builtin_clzll((unsigned long long)(n - 1));
    return (b - 15u) * 4u + (unsigned)(((n - 1) >> (b - 2)) & 3);
}

static inline cx_usize large_size(unsigned c) {
    unsigned b = 15 + c / 4, step = c % 4;
    return ((cx_usize)1 << b) + ((cx_usize)(step + 1) << (b - 2));
}

#include <stdint.h>
#ifdef _WIN32
#if defined(__x86_64__) || defined(_M_X64)
#include "calx_win32_min.h"
#else
#define WIN32_LEAN_AND_MEAN
#include <windows.h>
#endif
#else
#include <sys/mman.h>
#endif
#define CX_PROBE_ALLOCATOR
#include "calx_probe.h"
#ifdef CX_PROBE
/* An allocation of the program's, which this file's own functions don't count. */
#define CX_PROBE_ALLOC(n) ((void)(cx_probe_counts[CX_PROBE_ALLOCATIONS]++, cx_probe_counts[CX_PROBE_BYTES] += (n)))
#else
#define CX_PROBE_ALLOC(n) ((void)0)
#endif

/* Panics a plugin's heap gives, in calx_rt.c: full at its limit of `limit` bytes. */
CX_COLD void cx_panic_plugin_full(cx_usize limit);
CX_COLD void cx_panic_text(const char* at, const char* message);

/* --- plugin heaps (CLX-74) ------------------------------------------------------------------
 * Each plugin instance allocates from a heap of its own, which the host makes, so stopping the
 * instance, or a panic in it, frees all of its memory at once (CALX_SPEC.md, "Arenas and plugin
 * memory"). While a thread runs a plugin's call (`cx_plugin_call`, in calx_rt.c) its `cx_ph_cur`
 * is the heap, and every cx_alloc on it takes from that heap; outside one, cx_alloc is the
 * program's as always.
 *
 * The heaps share one range of addresses, reserved at the first heap and never given back, cut
 * into PH_SLOTS slots of PH_SLOT bytes, one for each heap. So a block's heap is where it is in
 * the range: cx_free and cx_realloc tell a heap's block from the program's with one compare,
 * whichever thread frees it and whether or not a plugin's call is running, and a heap's header
 * is at the start of its slot. A block of the program's stays the program's when a plugin's
 * call grows it, as runtime buffers that grow while a plugin prints must.
 *
 * In its slot, a heap cuts blocks from the front, in the program's 41 small sizes and its big
 * sizes above 32 KiB, and keeps a list of freed blocks of each size, so a heap that lives long,
 * as a global instance's does, takes back what it frees; a block freed at the front goes back to
 * it. Its memory is committed PH_STEP at a time as the front moves, up to the limit it was made
 * with, past which an allocation panics, as running out of memory does, which the plugin's call
 * catches. Resetting a heap forgets every block, keeps the first PH_KEEP bytes committed for the
 * next call, and gives the rest back to the system; freeing it gives back the whole slot. Either
 * way nothing it held is left: no block of a heap is ever in the program's own lists.
 *
 * A heap is used by one thread at a time, the one running its call, so it takes no lock; only
 * taking and giving back a slot does. Inside a plugin's call, a `parallel for` runs on that
 * thread alone, and starting a thread or sending on a queue made outside the heap panics (in
 * calx_rt.c and calx_thread.c), so no other thread is given a block that a reset would free. */

#if defined(CX_IOS)
/* An app on iOS has far less address space to reserve: 32 heaps of 64 MiB. */
#define PH_SLOT_SHIFT 26
#define PH_SLOTS 32
#elif __SIZEOF_POINTER__ == 4
/* A 32-bit program has 3 GiB of addresses for everything: 16 heaps of 32 MiB (CLX-936). */
#define PH_SLOT_SHIFT 25
#define PH_SLOTS 16
#else
/* 1024 heaps of up to 1 GiB, in 1 TiB of addresses, which costs nothing until it's used. */
#define PH_SLOT_SHIFT 30
#define PH_SLOTS 1024
#endif
#define PH_SLOT ((cx_usize)1 << PH_SLOT_SHIFT)
#define PH_SPAN ((cx_usize)PH_SLOTS << PH_SLOT_SHIFT)
#define PH_STEP ((cx_usize)1 << 20)
#define PH_KEEP ((cx_usize)1 << 20)
/* The header's room: blocks start this far into the slot, aligned for any of them. */
#define PH_HEAD ((cx_usize)4096)
#define PH_MAGIC 0x50484541u

typedef struct {
    cx_u32 magic;
    cx_u32 slot;
    int busy;         /* 1 while a call, reset or free is using this heap */
#ifdef CX_PLUGIN
    void* parent;     /* active plugin-local calls a host jump would skip */
    cx_u64 owner;     /* bound activation that made this heap, if any */
#endif
    cx_u8* base;      /* the slot, where this header is */
    cx_u8* bump;      /* where the next new block is cut */
    cx_u8* committed; /* the end of what's committed */
    cx_u8* end;       /* the end of what it may use: base + its limit */
    cx_usize live, blocks, peak;
    void* small[CLASSES];
    void* large[LARGE_CLASSES];
} cx_ph;

/* The heap this thread's allocations take from, or null. calx_rt.c sets it around a plugin's call. */
_Thread_local void* cx_ph_cur;
#ifdef CX_PLUGIN
/* Assigned lazily under ph_lock, even for a bound call without a host heap. */
_Thread_local cx_u64 cx_ph_owner;
static cx_u64 ph_next_owner;
#endif

/* The first address of the range; until it's reserved, the top PH_SPAN bytes of the address space,
 * where no block can be, so the compare below is never true. */
static uintptr_t ph_lo = (uintptr_t)0 - (uintptr_t)PH_SPAN;
static cx_u32 ph_ever_used = 0;
static int ph_lock;
#ifdef CX_PLUGIN
/* Zero is free. Keep the activation id outside the heap so an unwind can
 * find idle siblings without inspecting unrelated or decommitted heaps. */
static cx_u64 ph_slots[PH_SLOTS];
#else
static cx_u8 ph_slots[PH_SLOTS];
#endif
static cx_usize ph_heaps, ph_bytes; /* heaps not yet freed, and the bytes they have committed */

static inline int ph_owns(const void* p) { return (uintptr_t)p - __atomic_load_n(&ph_lo, __ATOMIC_RELAXED) < PH_SPAN; }

static inline cx_ph* ph_of(const void* p) {
    uintptr_t lo = __atomic_load_n(&ph_lo, __ATOMIC_RELAXED);
    return (cx_ph*)(lo + ((((uintptr_t)p - lo) >> PH_SLOT_SHIFT) << PH_SLOT_SHIFT));
}

static void ph_take(void) {
    while (__atomic_exchange_n(&ph_lock, 1, __ATOMIC_ACQUIRE)) CX_SPIN_PAUSE();
    CX_CRIT_ENTER();
}

static void ph_give(void) {
    CX_CRIT_LEAVE();
    __atomic_store_n(&ph_lock, 0, __ATOMIC_RELEASE);
}

#ifdef _WIN32
static cx_u8* ph_reserve(void) { return (cx_u8*)VirtualAlloc(NULL, PH_SPAN, MEM_RESERVE, PAGE_NOACCESS); }
static int ph_commit_os(cx_u8* p, cx_usize n) { return VirtualAlloc(p, n, MEM_COMMIT, PAGE_READWRITE) != NULL; }
static void ph_release_os(cx_u8* p, cx_usize n) { VirtualFree(p, n, MEM_DECOMMIT); }
#else
static cx_u8* ph_reserve(void) {
    void* p = mmap(NULL, PH_SPAN, PROT_NONE, MAP_PRIVATE | MAP_ANONYMOUS | MAP_NORESERVE, -1, 0);
    return p == MAP_FAILED ? NULL : (cx_u8*)p;
}
static int ph_commit_os(cx_u8* p, cx_usize n) { return mprotect(p, n, PROT_READ | PROT_WRITE) == 0; }
/* Mapped again over itself, unreadable: its pages go back to the system at once, on Linux and
 * macOS alike, and the addresses stay reserved. */
static void ph_release_os(cx_u8* p, cx_usize n) {
    (void)mmap(p, n, PROT_NONE, MAP_PRIVATE | MAP_ANONYMOUS | MAP_NORESERVE | MAP_FIXED, -1, 0);
}
#endif

/* Set while a plugin library bound to this program allocates in one of its heaps (CLX-623): a
 * heap that can't give the block gives null then, and the library panics in its own runtime,
 * where its catch puts its state back, rather than this program panicking on the library's stack,
 * past frames whose state nothing would put back. */
static _Thread_local int ph_trying;

/* A heap that can't give a block: full at its limit, or with `oom`, the system out of memory.
 * Panics, or gives null to a plugin library's allocation. */
static __attribute__((cold, noinline)) void* ph_short(cx_ph* h, int oom) {
    if (ph_trying) return NULL;
    if (oom) cx_panic_capacity();
    cx_panic_plugin_full((cx_usize)(h->end - h->base));
    return NULL;
}

/* Commits up to `want`, PH_STEP at a time: 1, or 0 when the system has no memory for it. */
static __attribute__((cold, noinline)) int ph_commit(cx_ph* h, cx_u8* want) {
    cx_usize more = (cx_usize)(want - h->committed);
    more = (more + PH_STEP - 1) & ~(PH_STEP - 1);
    if (more > (cx_usize)(h->end - h->committed)) more = (cx_usize)(h->end - h->committed);
    if (!ph_commit_os(h->committed, more)) return 0;
    __atomic_store_n(&h->committed, h->committed + more, __ATOMIC_RELAXED);
    __atomic_fetch_add(&ph_bytes, more, __ATOMIC_RELAXED);
    return 1;
}

/* A block of `span` bytes from the front, when the heap has no freed one of its size. */
static void* ph_bump(cx_ph* h, cx_usize span) {
    cx_usize pad = ((span & 31) == 0 && ((uintptr_t)h->bump & 16)) ? 16 : 0;
    if (pad + span > (cx_usize)(h->end - h->bump)) return ph_short(h, 0);
    cx_u8* p = h->bump + pad;
    if (p + span > h->committed && !ph_commit(h, p + span)) return ph_short(h, 1);
    h->bump = p + span;
    return p;
}

/* A block of 24 takes 32 here, so the ones cut after it stay aligned to 16. */
static inline cx_usize ph_span(cx_usize n) { return n <= SMALL_MAX ? (class_size(small_class(n)) + 15) & ~(cx_usize)15 : large_size(large_class(n)); }

static inline void** ph_list(cx_ph* h, cx_usize n) {
    return n <= SMALL_MAX ? &h->small[small_class(n)] : &h->large[large_class(n)];
}

static void* ph_alloc(cx_ph* h, cx_usize n) {
    /* Too big for any heap's slot, so too big for its sizes' arithmetic too. */
    if (n > PH_SLOT) return ph_short(h, 0);
    cx_usize span = ph_span(n);
    void** list = ph_list(h, n);
    void* p = *list;
    if (p) {
        *list = *(void**)p;
    } else {
        p = ph_bump(h, span);
        if (!p) return NULL;
    }
    cx_usize live = h->live + span;
    __atomic_store_n(&h->live, live, __ATOMIC_RELAXED);
    __atomic_store_n(&h->blocks, h->blocks + 1, __ATOMIC_RELAXED);
    if (live > h->peak) __atomic_store_n(&h->peak, live, __ATOMIC_RELAXED);
    return p;
}

static __attribute__((noinline, cold)) void ph_free(cx_ph* h, void* p, cx_usize n) {
    cx_usize span = ph_span(n);
    __atomic_store_n(&h->live, h->live - span, __ATOMIC_RELAXED);
    __atomic_store_n(&h->blocks, h->blocks - 1, __ATOMIC_RELAXED);
    if ((cx_u8*)p + span == h->bump) {
        h->bump = (cx_u8*)p;
        return;
    }
    void** list = ph_list(h, n);
    *(void**)p = *list;
    *list = p;
}

static void* ph_realloc(cx_ph* h, void* p, cx_usize old, cx_usize n, cx_usize keep) {
    cx_usize was = ph_span(old);
    if (n <= PH_SLOT) {
        cx_usize span = ph_span(n);
        if (span == was) return p;
        /* The block at the front grows or shrinks where it is, keeping 32-byte alignment when needed.
         * It grows only when no freed block of its new size waits: taking new memory past one would
         * leave a block behind each time something small lands after a list that grew, and a heap
         * that lives as long as a player stays would never stop growing. */
        if ((cx_u8*)p + was == h->bump && ((span & 31) != 0 || ((uintptr_t)p & 31) == 0) &&
            span <= (cx_usize)(h->end - (cx_u8*)p) && (span < was || !*ph_list(h, n))) {
            if ((cx_u8*)p + span > h->committed && !ph_commit(h, (cx_u8*)p + span)) return ph_short(h, 1);
            h->bump = (cx_u8*)p + span;
            cx_usize live = h->live - was + span;
            __atomic_store_n(&h->live, live, __ATOMIC_RELAXED);
            if (live > h->peak) __atomic_store_n(&h->peak, live, __ATOMIC_RELAXED);
            return p;
        }
    }
    void* q = ph_alloc(h, n);
    if (!q) return NULL;
    cx_usize most = old < n ? old : n;
    memcpy(q, p, keep < most ? keep : most);
    ph_free(h, p, old);
    return q;
}

/* Forgets every block, and gives back what's committed past the first PH_KEEP bytes. */
static void ph_clear(cx_ph* h) {
    cx_panic_trace_purge_heap(h);
    memset(h->small, 0, sizeof h->small);
    memset(h->large, 0, sizeof h->large);
    h->bump = h->base + PH_HEAD;
    __atomic_store_n(&h->live, 0, __ATOMIC_RELAXED);
    __atomic_store_n(&h->blocks, 0, __ATOMIC_RELAXED);
    cx_u8* keep = h->base + PH_KEEP;
    if (h->committed > keep) {
        ph_release_os(keep, (cx_usize)(h->committed - keep));
        __atomic_fetch_sub(&ph_bytes, (cx_usize)(h->committed - keep), __ATOMIC_RELAXED);
        __atomic_store_n(&h->committed, keep, __ATOMIC_RELAXED);
    }
}

cx_u64 cx_plugin_heap_new(cx_usize limit) {
    if (limit == 0 || limit > PH_SLOT) limit = PH_SLOT;
    if (limit < PH_KEEP) limit = PH_KEEP;
    limit = (limit + PH_STEP - 1) & ~(PH_STEP - 1);
    ph_take();
    if (__atomic_load_n(&ph_lo, __ATOMIC_RELAXED) == (uintptr_t)0 - (uintptr_t)PH_SPAN) {
        cx_u8* r = ph_reserve();
        if (!r) {
            ph_give();
            return 0;
        }
        __atomic_store_n(&ph_lo, (uintptr_t)r, __ATOMIC_RELEASE);
    }
    __atomic_store_n(&ph_ever_used, 1, __ATOMIC_RELEASE);
    cx_u32 slot = PH_SLOTS;
    for (cx_u32 i = 0; i < PH_SLOTS; i++) {
        if (!ph_slots[i]) {
            slot = i;
            break;
        }
    }
    if (slot == PH_SLOTS) {
        ph_give();
        return 0;
    }
#ifdef CX_PLUGIN
    if (cx_ph_owner == CX_PH_OWNER_PENDING) cx_ph_owner = ++ph_next_owner;
    ph_slots[slot] = cx_ph_owner ? cx_ph_owner : CX_PH_OWNER_PENDING;
#else
    ph_slots[slot] = 1;
#endif
    __atomic_fetch_add(&ph_heaps, 1, __ATOMIC_RELAXED);
    ph_give();
    cx_u8* base = (cx_u8*)ph_lo + ((cx_usize)slot << PH_SLOT_SHIFT);
    if (!ph_commit_os(base, PH_KEEP)) {
        ph_take();
        ph_slots[slot] = 0;
        __atomic_fetch_sub(&ph_heaps, 1, __ATOMIC_RELAXED);
        ph_give();
        return 0;
    }
    __atomic_fetch_add(&ph_bytes, PH_KEEP, __ATOMIC_RELAXED);
    cx_ph* h = (cx_ph*)base;
    memset(h, 0, sizeof *h);
    h->magic = PH_MAGIC;
    h->slot = slot;
#ifdef CX_PLUGIN
    h->owner = cx_ph_owner;
#endif
    h->base = base;
    h->bump = base + PH_HEAD;
    h->committed = base + PH_KEEP;
    h->end = base + limit;
    return (cx_u64)(uintptr_t)h;
}

/* Claims `heap` for a plugin's call, giving 0 if another call, reset or free is already using it. */
int cx_ph_enter(cx_u64 heap) {
    cx_ph* h = (cx_ph*)(uintptr_t)heap;
    if (__atomic_exchange_n(&h->busy, 1, __ATOMIC_ACQUIRE)) return 0;
#ifdef CX_PLUGIN
    h->parent = cx_ph_cur;
#endif
    return 1;
}

/* Finishes a plugin's call on `heap`, resetting it first when `reset` is set. */
void cx_ph_leave(cx_u64 heap, int reset) {
    cx_ph* h = (cx_ph*)(uintptr_t)heap;
    if (reset) ph_clear(h);
    __atomic_store_n(&h->busy, 0, __ATOMIC_RELEASE);
}

void cx_plugin_heap_reset(cx_u64 heap) {
    cx_ph* h = (cx_ph*)(uintptr_t)heap;
    if (!h) return;
    if (__atomic_exchange_n(&h->busy, 1, __ATOMIC_ACQUIRE)) {
        cx_panic_text("<plugin>", "a plugin's heap can't be reset while its call is running");
    }
    ph_clear(h);
    __atomic_store_n(&h->busy, 0, __ATOMIC_RELEASE);
}

static void ph_release_claimed(cx_ph* h) {
    cx_panic_trace_purge_heap(h);
    cx_u32 slot = h->slot;
    cx_usize committed = (cx_usize)(h->committed - h->base);
#ifdef CX_PLUGIN
    if (h->owner) {
        /* Stop advertising this heap before its header becomes inaccessible.
         * The slot stays occupied until the OS has released the memory. */
        ph_take();
        ph_slots[slot] = CX_PH_OWNER_PENDING;
        ph_give();
    }
#endif
    ph_release_os(h->base, committed);
    __atomic_fetch_sub(&ph_bytes, committed, __ATOMIC_RELAXED);
    ph_take();
    ph_slots[slot] = 0;
    __atomic_fetch_sub(&ph_heaps, 1, __ATOMIC_RELAXED);
    ph_give();
}

void cx_plugin_heap_free(cx_u64 heap) {
    cx_ph* h = (cx_ph*)(uintptr_t)heap;
    if (!h) return;
    if (__atomic_exchange_n(&h->busy, 1, __ATOMIC_ACQUIRE)) {
        cx_panic_text("<plugin>", "a plugin's heap can't be freed while its call is running");
    }
    ph_release_claimed(h);
}

#ifdef CX_PLUGIN
/* A host panic jumped past the local Heap.run frames. Release borrowed heaps,
 * but reclaim only those whose owning activation is being abandoned. */
void cx_ph_abandon(void* before) {
    while (cx_ph_cur && cx_ph_cur != CX_PH_HOST && cx_ph_cur != before) {
        cx_ph* h = cx_ph_cur;
        cx_ph_cur = h->parent;
        if (cx_ph_owner && h->owner == cx_ph_owner) ph_release_claimed(h);
        else cx_ph_leave((cx_u64)(uintptr_t)h, 1);
    }
}

/* A jump also skips drops for heaps not on the active chain. After restoring
 * the copy-out state, claim only idle heaps made by this activation. */
void cx_ph_reclaim(cx_u64 owner) {
    if (!owner || owner == CX_PH_OWNER_PENDING) return;
    uintptr_t lo = __atomic_load_n(&ph_lo, __ATOMIC_RELAXED);
    ph_take();
    for (cx_u32 i = 0; i < PH_SLOTS; i++) {
        if (ph_slots[i] != owner) continue;
        cx_ph* h = (cx_ph*)(lo + ((cx_usize)i << PH_SLOT_SHIFT));
        if (__atomic_exchange_n(&h->busy, 1, __ATOMIC_ACQUIRE)) continue;
        ph_give();
        ph_release_claimed(h);
        ph_take();
    }
    ph_give();
}
#endif

cx_usize cx_plugin_heap_info(cx_u64 heap, cx_u32 what) {
    const cx_ph* h = (const cx_ph*)(uintptr_t)heap;
    if (!h) return 0;
    switch (what) {
    case 0: return __atomic_load_n(&h->live, __ATOMIC_RELAXED);
    case 1: return __atomic_load_n(&h->blocks, __ATOMIC_RELAXED);
    case 2: return (cx_usize)(__atomic_load_n(&h->committed, __ATOMIC_RELAXED) - h->base);
    case 3: return __atomic_load_n(&h->peak, __ATOMIC_RELAXED);
    default: return (cx_usize)(h->end - h->base);
    }
}

/* What every heap holds, the program's: 0 the bytes they have committed, 1 how many there are. */
cx_usize cx_plugin_memory(cx_u32 what) {
    return what ? __atomic_load_n(&ph_heaps, __ATOMIC_RELAXED) : __atomic_load_n(&ph_bytes, __ATOMIC_RELAXED);
}

/* For calx_rt.c, for a plugin library bound to this program (CLX-623): where every heap is, which
 * the library frees its blocks in by, and the limit of the one this thread's call is in. */
void cx_ph_range(cx_usize* lo, cx_usize* span, cx_usize* limit) {
    *lo = (cx_usize)__atomic_load_n(&ph_lo, __ATOMIC_RELAXED);
    *span = PH_SPAN;
    void* h = cx_ph_cur;
#ifdef CX_PLUGIN
    if (h == CX_PH_HOST) h = NULL;
#endif
    *limit = h ? cx_plugin_heap_info((cx_u64)(uintptr_t)h, 4) : 0;
}

static void* ph_cur_alloc(cx_usize n);

/* And how it allocates in the heap: as cx_alloc and cx_realloc_keep, but null for a block the heap
 * can't give, for the library to panic over. The heap is asked straight: clang takes cx_alloc's
 * promise never to give null, so a null must not come through it. */
void* cx_ph_lend(cx_usize n) {
    CX_PROBE_ALLOC(n);
    ph_trying = 1;
    void* p = cx_ph_cur ? ph_cur_alloc(n) : cx_alloc(n);
    ph_trying = 0;
    return p;
}

void* cx_ph_relend(void* p, cx_usize old, cx_usize n, cx_usize keep) {
    if (!p) return cx_ph_lend(n);
    CX_PROBE_ALLOC(n);
    ph_trying = 1;
    void* q = cx_realloc_keep(p, old, n, keep);
    ph_trying = 0;
    return q;
}

#ifdef CX_PLUGIN
/* A plugin library's allocations inside its host's plugin heap (CLX-623): while a call of the
 * host's runs the library in one, its `cx_ph_cur` is CX_PH_HOST, and every cx_alloc is the host's.
 * A block is the host's by where it is, as a heap's own is, so cx_free and cx_realloc give it back
 * to the host whichever call frees it. The range is the host's, set by calx_rt.c as such a call
 * starts; until then it's empty, so the compare is never true. A block the host's heap can't give
 * panics here, as the heap's limit, `cx_host_limit`, says. */
void* (*cx_host_alloc)(cx_usize n);
void (*cx_host_free)(void* p, cx_usize n);
void* (*cx_host_realloc)(void* p, cx_usize old, cx_usize n, cx_usize keep);
__UINTPTR_TYPE__ cx_host_lo;
cx_usize cx_host_span;
_Thread_local cx_usize cx_host_limit;

static inline int host_owns(const void* p) {
    cx_usize span = __atomic_load_n(&cx_host_span, __ATOMIC_ACQUIRE);
    return span && (uintptr_t)p - __atomic_load_n(&cx_host_lo, __ATOMIC_RELAXED) < span;
}

static __attribute__((cold, noinline)) void host_full(void) { cx_panic_plugin_full(cx_host_limit); }

static inline void* host_got(void* p) {
    if (__builtin_expect(!p, 0)) host_full();
    return p;
}
#endif

/* For calx_rt.c and calx_thread.c: whether `p` is in the heap this thread's call runs in. */
int cx_ph_mine(const void* p) {
#ifdef CX_PLUGIN
    if (cx_ph_cur == CX_PH_HOST) return host_owns(p);
#endif
    return cx_ph_cur && ph_owns(p) && ph_of(p) == (cx_ph*)cx_ph_cur;
}

/* A block from the heap this thread's call runs in: one of its own, or in a plugin library, its
 * host's (CLX-623). */
static __attribute__((noinline, cold)) void* ph_cur_alloc(cx_usize n) {
#ifdef CX_PLUGIN
    if (cx_ph_cur == CX_PH_HOST) return host_got(cx_host_alloc(n));
#endif
    return ph_alloc((cx_ph*)cx_ph_cur, n);
}

/* Frees or grows `p` if it's a heap's block, or in a plugin library its host's, giving 1; 0 for
 * a block of the program's own. */
static inline int ph_free_any(void* p, cx_usize n) {
#ifndef CX_PLUGIN
    if (__builtin_expect(!__atomic_load_n(&ph_ever_used, __ATOMIC_RELAXED), 1)) return 0;
#endif
    if (__builtin_expect(ph_owns(p), 0)) {
        ph_free(ph_of(p), p, n);
        return 1;
    }
#ifdef CX_PLUGIN
    if (__builtin_expect(host_owns(p), 0)) {
        cx_host_free(p, n);
        return 1;
    }
#endif
    return 0;
}

#ifdef CX_MALLOC

typedef struct {
    void* base;
    cx_usize size;
    cx_usize state;
    cx_usize pad;
} block_head; /* 32 bytes; paired with 32-byte alignment so 256-bit SIMD values in List/Box are aligned */

#define LIVE 0x4C495645u
#define FREED 0x46524545u

static cx_usize live;

static CX_COLD void bad_free(const char* what) {
    fprintf(stderr, "calx: %s; this is a bug in calx, please report it\n", what);
    fflush(stderr);
    cx_looks_end();
    _Exit(102);
}

static block_head* head_of(void* p, cx_usize size) {
    block_head* h = (block_head*)p - 1;
    if (h->state != LIVE) bad_free(h->state == FREED ? "a block was freed twice" : "a block that wasn't allocated was freed");
    if (h->size != size) bad_free("a block was freed with a size it wasn't allocated with");
    return h;
}

/* With CALX_LEAKS=1, each block has a record in front of its header: the return addresses of the
 * calls that allocated it, innermost first, and its place in a list of every block allocated, so
 * the leak check can say where each block left was allocated. Whether to keep them is settled at
 * the first allocation, so every block has a record or none does. */
#define TRACK_FRAMES 14

typedef struct track_rec {
    struct track_rec* prev;
    struct track_rec* next;
    void* at[TRACK_FRAMES];
} track_rec; /* 128 bytes, so the block after it is still as aligned as malloc's */

static track_rec tracked = {&tracked, &tracked, {0}};
static int tracking = -1; /* -1 until the first allocation looks */

static int track_on(void) {
    int t = __atomic_load_n(&tracking, __ATOMIC_RELAXED);
    if (t < 0) {
        const char* v = getenv("CALX_LEAKS");
        t = v && strcmp(v, "1") == 0;
        __atomic_store_n(&tracking, t, __ATOMIC_RELAXED);
    }
    return t;
}

#ifdef _WIN32
#if defined(__x86_64__) || defined(_M_X64)
#include "calx_win32_min.h"
#else
#define WIN32_LEAN_AND_MEAN
#include <windows.h>
#endif
static SRWLOCK track_lock = SRWLOCK_INIT;
static void track_take(void) {
    AcquireSRWLockExclusive(&track_lock);
    CX_CRIT_ENTER();
}
static void track_give(void) {
    CX_CRIT_LEAVE();
    ReleaseSRWLockExclusive(&track_lock);
}

/* Windows unwinds from the program's tables: clang's x64 frame pointer doesn't point at the one
 * before it. The walk is the runtime's, which on Arm finds each caller as debuggers do. */
static __attribute__((noinline, disable_tail_calls)) void track_stack(void** at) {
    int n = cx_stack_capture(at, TRACK_FRAMES, 1);
    for (int i = n; i < TRACK_FRAMES; i++) at[i] = 0;
}
#else
#include <pthread.h>
#include <stdint.h>
static pthread_mutex_t track_lock = PTHREAD_MUTEX_INITIALIZER;
static void track_take(void) {
    pthread_mutex_lock(&track_lock);
    CX_CRIT_ENTER();
}
static void track_give(void) {
    CX_CRIT_LEAVE();
    pthread_mutex_unlock(&track_lock);
}

/* This thread's stack, which the walk below never reads outside of; `track_hi` is 1 if it isn't
 * known, so the walk reads nothing. */
static _Thread_local uintptr_t track_lo, track_hi;

/* The frame pointers' chain, which a debug build keeps, since it's compiled at -O0: each frame
 * holds the one before it and the return address after that. */
static __attribute__((noinline)) void track_stack(void** at) {
    if (!track_hi) {
#if defined(__APPLE__)
        /* macOS gives a thread's stack by its top (CLX-277). */
        pthread_t self = pthread_self();
        track_hi = (uintptr_t)pthread_get_stackaddr_np(self);
        track_lo = track_hi - pthread_get_stacksize_np(self);
#else
        pthread_attr_t a;
        void* lo;
        size_t size;
        track_hi = 1;
        if (pthread_getattr_np(pthread_self(), &a) == 0) {
            if (pthread_attr_getstack(&a, &lo, &size) == 0) {
                track_lo = (uintptr_t)lo;
                track_hi = (uintptr_t)lo + size;
            }
            pthread_attr_destroy(&a);
        }
#endif
    }
    uintptr_t fp = (uintptr_t)__builtin_frame_address(0);
    int i = 0;
    while (i < TRACK_FRAMES && fp >= track_lo && fp + 2 * sizeof(void*) <= track_hi && fp % sizeof(void*) == 0) {
        void** frame = (void**)fp;
        if (!frame[1]) break;
        at[i++] = frame[1];
        uintptr_t up = (uintptr_t)frame[0];
        if (up <= fp) break;
        fp = up;
    }
    while (i < TRACK_FRAMES) at[i++] = 0;
}
#endif

static void track_link(track_rec* r) {
    track_take();
    r->prev = &tracked;
    r->next = tracked.next;
    tracked.next->prev = r;
    tracked.next = r;
    track_give();
}

static void track_unlink(track_rec* r) {
    track_take();
    r->prev->next = r->next;
    r->next->prev = r->prev;
    track_give();
}

static void to_stderr(const char* s) { fputs(s, stderr); }

int cx_alloc_report(void) {
    if (__atomic_load_n(&tracking, __ATOMIC_RELAXED) != 1) return 0;
    track_take();
    /* Oldest first, which is the list's end, and at most 20. */
    int shown = 0;
    cx_usize left = 0;
    for (track_rec* r = tracked.prev; r != &tracked; r = r->prev) {
        if (shown == 20) {
            left++;
            continue;
        }
        block_head* h = (block_head*)(r + 1);
        int n = 0;
        while (n < TRACK_FRAMES && r->at[n]) n++;
        fprintf(stderr, "a block of %llu bytes, allocated\n", (unsigned long long)h->size);
        cx_trace_frames(to_stderr, r->at, n);
        shown++;
    }
    if (left) fprintf(stderr, "and %llu more\n", (unsigned long long)left);
    track_give();
    return 1;
}

void* cx_alloc(cx_usize size) {
#ifndef CX_PLUGIN
    if (__builtin_expect(__atomic_load_n(&ph_ever_used, __ATOMIC_RELAXED), 0) && __builtin_expect(cx_ph_cur != NULL, 0)) return ph_cur_alloc(size);
#else
    if (__builtin_expect(cx_ph_cur != NULL, 0)) return ph_cur_alloc(size);
#endif
    int t = track_on();
    cx_usize extra = t ? sizeof(track_rec) : 0;
    cx_usize pad = 31;
    if (size >= TOO_BIG - sizeof(block_head) - extra - pad) cx_panic_capacity();
    char* m = (char*)malloc(extra + sizeof(block_head) + pad + size);
    if (!m) cx_panic_capacity();
    cx_usize raw = (cx_usize)(m + extra + sizeof(block_head));
    char* p = (char*)((raw + 31u) & ~(cx_usize)31u);
    block_head* h = (block_head*)p - 1;
    h->base = m;
    h->size = size;
    h->state = LIVE;
    h->pad = 0;
    __atomic_fetch_add(&live, 1, __ATOMIC_RELAXED);
    if (t) {
        track_rec* r = (track_rec*)h - 1;
        track_stack(r->at);
        track_link(r);
    }
    return p;
}

void* cx_realloc(void* p, cx_usize old, cx_usize size) {
    if (!p) return cx_alloc(size);
    if (ph_owns(p)) return ph_realloc(ph_of(p), p, old, size, old);
#ifdef CX_PLUGIN
    if (host_owns(p)) return host_got(cx_host_realloc(p, old, size, old));
#endif
    int t = track_on();
    cx_usize extra = t ? sizeof(track_rec) : 0;
    cx_usize pad = 31;
    if (size >= TOO_BIG - sizeof(block_head) - extra - pad) cx_panic_capacity();
    block_head* was = head_of(p, old);
    void* old_base = was->base;
    if (t) track_unlink((track_rec*)was - 1);
    char* m = (char*)malloc(extra + sizeof(block_head) + pad + size);
    if (!m) cx_panic_capacity();
    cx_usize raw = (cx_usize)(m + extra + sizeof(block_head));
    char* q = (char*)((raw + 31u) & ~(cx_usize)31u);
    cx_usize copy_n = old < size ? old : size;
    if (copy_n) memcpy(q, p, copy_n);
    block_head* h = (block_head*)q - 1;
    h->base = m;
    h->size = size;
    h->state = LIVE;
    h->pad = 0;
    if (t) {
        track_rec* old_r = (track_rec*)was - 1;
        track_rec* r = (track_rec*)h - 1;
        memcpy(r->at, old_r->at, sizeof r->at);
        track_link(r);
    }
    was->state = FREED;
    free(old_base);
    return q;
}

/* realloc decides what it copies. */
void* cx_realloc_keep(void* p, cx_usize old, cx_usize size, cx_usize keep) {
    if (p && ph_owns(p)) return ph_realloc(ph_of(p), p, old, size, keep);
#ifdef CX_PLUGIN
    if (p && host_owns(p)) return host_got(cx_host_realloc(p, old, size, keep));
#endif
    return cx_realloc(p, old, size);
}

void cx_free(void* p, cx_usize size) {
    if (!p) return;
    if (ph_free_any(p, size)) return;
    block_head* h = head_of(p, size);
    void* base = h->base;
    h->state = FREED;
    __atomic_fetch_sub(&live, 1, __ATOMIC_RELAXED);
    if (__atomic_load_n(&tracking, __ATOMIC_RELAXED) == 1) {
        track_rec* r = (track_rec*)h - 1;
        track_unlink(r);
    }
    free(base);
}

cx_usize cx_alloc_live(void) { return __atomic_load_n(&live, __ATOMIC_RELAXED); }

/* malloc keeps what it keeps. */
cx_usize cx_alloc_trim(void) { return 0; }
void cx_alloc_idle(void) {}
int cx_alloc_idle_step(void) { return 0; }
cx_usize cx_alloc_trim_test(int what, cx_usize n) {
    (void)what;
    (void)n;
    return 0;
}

#else

#ifdef _WIN32
#if defined(__x86_64__) || defined(_M_X64)
#include "calx_win32_min.h"
#else
#define WIN32_LEAN_AND_MEAN
#include <windows.h>
#endif
#else
#include <pthread.h>
#include <sched.h>
#include <sys/mman.h>
#include <time.h>
#include <unistd.h>
#endif

/* Small blocks' pages, and the most of them the reserved range holds: 16 GiB, or 1 GiB of a 32-bit
 * program's 3 GiB of addresses. */
#define PAGE_SHIFT 16
#define PAGE ((cx_usize)1 << PAGE_SHIFT)
#if __SIZEOF_POINTER__ == 4
#define ARENA_PAGES ((cx_u32)1 << 14)
#else
#define ARENA_PAGES ((cx_u32)1 << 18)
#endif
#define NO_PAGE 0xFFFFFFFFu
/* Blocks bigger than this aren't rounded up or cached: a quarter more of 64 MiB is too much to
 * commit for nothing, and such blocks are rarely freed and made again. */
#define HUGE_BLOCK ((cx_usize)64 << 20)
#define CACHE_MAX ((cx_usize)256 << 20)
/* How long a cached big block keeps its pages, in milliseconds, as mimalloc's purge delay is. Not
 * mimalloc's 10: a block freed in one tick of a program's loop and taken in the next, 50 ms on in
 * a game server's, would fault on all its pages each tick. */
#define PURGE_MS 100

/* Optional allocator tuning flags, initialized lazily on cold paths (never on small-block fast path):
 * as the arena is reserved, and before a large block is taken or kept. */
static int alloc_cfg_ready = 0;
static int alloc_low_mem = 0;
static int alloc_hugepages = 0;
static cx_usize alloc_cache_max = CACHE_MAX;
static cx_u64 alloc_purge_ms = PURGE_MS;

static const cx_u32 kept[CLASSES];
static cx_u32 kept_lim[CLASSES];

static void alloc_cfg_init(void) {
    int state = __atomic_load_n(&alloc_cfg_ready, __ATOMIC_ACQUIRE);
    if (state == 2) return;
    int expected = 0;
    if (!__atomic_compare_exchange_n(&alloc_cfg_ready, &expected, 1, 0, __ATOMIC_ACQ_REL, __ATOMIC_ACQUIRE)) {
        while (__atomic_load_n(&alloc_cfg_ready, __ATOMIC_ACQUIRE) != 2) CX_SPIN_PAUSE();
        return;
    }
    const char* lm = getenv("CALX_ALLOC_LOW_MEM");
    int low = lm && strcmp(lm, "1") == 0;
    const char* hp = getenv("CALX_HUGEPAGES");
    int huge = hp && strcmp(hp, "1") == 0;
    __atomic_store_n(&alloc_low_mem, low, __ATOMIC_RELAXED);
    __atomic_store_n(&alloc_hugepages, huge, __ATOMIC_RELAXED);
    alloc_cache_max = low ? ((cx_usize)16 << 20) : CACHE_MAX;
    alloc_purge_ms = low ? 10 : PURGE_MS;
    if (low) {
        for (unsigned i = 0; i < CLASSES; i++) kept_lim[i] = kept[i] > 16 ? kept[i] >> 2 : 4;
    }
    __atomic_store_n(&alloc_cfg_ready, 2, __ATOMIC_RELEASE);
}
/* The system's pages, which memory goes back to it in: 4 KiB on x86 and on every Windows, 16 KiB
 * on Apple Silicon, and 4, 16 or 64 KiB on Arm Linux (CLX-274). Asked for as the arena is
 * reserved, before any page is cut, and 4 KiB until then, which only rounds what's asked of the
 * system, and the system rounds it again. */
static unsigned os_page_shift = 12;
#define OS_PAGE ((cx_usize)1 << os_page_shift)

/* --- the system ------------------------------------------------------------------------- */

/* Memory straight from the system, or NULL where it has none to give. */
static void* os_try_alloc(cx_usize n) {
    alloc_cfg_init();
#ifdef _WIN32
    if (alloc_hugepages && n > HUGE_BLOCK) {
        SIZE_T lp = GetLargePageMinimum();
        if (lp > 0) {
            cx_usize rounded = (n + lp - 1) & ~(lp - 1);
            void* hp = VirtualAlloc(NULL, rounded, MEM_RESERVE | MEM_COMMIT | MEM_LARGE_PAGES, PAGE_READWRITE);
            if (hp) return hp;
        }
    }
    return VirtualAlloc(NULL, n, MEM_RESERVE | MEM_COMMIT, PAGE_READWRITE);
#else
    void* p = mmap(NULL, n, PROT_READ | PROT_WRITE, MAP_PRIVATE | MAP_ANONYMOUS, -1, 0);
#ifdef MADV_HUGEPAGE
    if (p != MAP_FAILED && alloc_hugepages && n >= ((cx_usize)2 << 20)) madvise(p, n, MADV_HUGEPAGE);
#endif
    return p == MAP_FAILED ? NULL : p;
#endif
}

static void* os_alloc(cx_usize n) {
    void* p = os_try_alloc(n);
    if (!p) cx_panic_capacity();
    return p;
}

static void os_free(void* p, cx_usize n) {
#ifdef _WIN32
    (void)n;
    VirtualFree(p, 0, MEM_RELEASE);
#else
    munmap(p, n);
#endif
}

/* A spin lock. Each one is held for a few instructions, so waiting is short, but a thread that
 * waits long lets the holder run. */
static void lock(int* l) {
    int spins = 0;
    while (__atomic_exchange_n(l, 1, __ATOMIC_ACQUIRE)) {
        while (__atomic_load_n(l, __ATOMIC_RELAXED)) {
            if (++spins < 64) {
                CX_SPIN_PAUSE();
            } else {
#ifdef _WIN32
                SwitchToThread();
#else
                sched_yield();
#endif
                spins = 0;
            }
        }
    }
    /* A panic while it's held can't be caught: the lock would stay held (CLX-535). */
    CX_CRIT_ENTER();
}

static void unlock(int* l) {
    CX_CRIT_LEAVE();
    __atomic_store_n(l, 0, __ATOMIC_RELEASE);
}

static inline cx_usize pages(cx_usize n) { return (n + OS_PAGE - 1) & ~(OS_PAGE - 1); }

/* --- pages ----------------------------------------------------------------------------- */

/* A page is new until it's first taken; cut from by one thread; sealed once that thread cuts no
 * more from it, with `cut` the blocks it cut; then free, given back to the system, until it's
 * taken again. */
enum { PAGE_NEW = 0, PAGE_CUTTING = 1, PAGE_SEALED = 2, PAGE_FREE = 3 };

typedef struct {
    cx_u16 cut;
    cx_u16 seen;  /* while a trim counts: its blocks in the shared lists */
    cx_u16 holes; /* blocks given back with the system pages they're on, in no list (CLX-119) */
    cx_u8 state;
    cx_u8 cls;
} page_info;

/* Each page's state, and the free pages' numbers, ARENA_PAGES of each: 3 MiB, in a range reserved
 * with the arena's and committed TABLE_STEP entries at a time as pages are first taken, so a
 * program that uses 64 MiB of small blocks has 12 KiB of them. As static arrays they cost every
 * program all 3 MiB on Windows, which charges an image's writable sections in full when it loads,
 * touched or not. Only the entries of pages taken, below `next_page`, are ever read. */
#define TABLE_STEP 1024u
static cx_u8* arena;
static int arena_tried;
static page_info* page_of;
static int page_lock;
static cx_u32 next_page;
static cx_u32* free_pages;
static cx_u32 free_count;
static cx_u32 table_room; /* entries of both committed */
/* Pages taken since the last trim a thread made as it took one. */
static cx_u32 taken_since_trim;

static inline cx_u32 page_number(const void* p) {
    cx_usize at = (cx_usize)((const cx_u8*)p - arena);
    return arena && (const cx_u8*)p >= arena && at < (cx_usize)ARENA_PAGES << PAGE_SHIFT ? (cx_u32)(at >> PAGE_SHIFT) : NO_PAGE;
}

static cx_u8* reserve(cx_usize n) {
#ifdef _WIN32
    return (cx_u8*)VirtualAlloc(NULL, n, MEM_RESERVE, PAGE_READWRITE);
#else
    void* a = mmap(NULL, n, PROT_READ | PROT_WRITE, MAP_PRIVATE | MAP_ANONYMOUS | MAP_NORESERVE, -1, 0);
    return a == MAP_FAILED ? NULL : (cx_u8*)a;
#endif
}

static void reserve_arena(void) {
    /* Before the first small block is cut, as cx_free reads CALX_ALLOC_LOW_MEM's setting for
     * small blocks too, and a program may never take a large one. */
    alloc_cfg_init();
#ifdef _WIN32
    SYSTEM_INFO si;
    GetSystemInfo(&si);
    cx_usize size = si.dwPageSize;
#else
    long got = sysconf(_SC_PAGESIZE);
    cx_usize size = got > 0 ? (cx_usize)got : 4096;
#endif
    /* A power of 2 that fits in a page, or the arena's pages go back whole. */
    if (size & (size - 1) || size > PAGE) size = PAGE;
    os_page_shift = (unsigned)__builtin_ctzll((unsigned long long)size);
    cx_u8* tables = reserve((cx_usize)ARENA_PAGES * (sizeof(page_info) + sizeof(cx_u32)));
    if (!tables) return;
    arena = reserve((cx_usize)ARENA_PAGES << PAGE_SHIFT);
#ifdef MADV_HUGEPAGE
    /* Small blocks are most of what many programs read and write. A page given back takes only its
     * own 64 KiB out of the huge page it's in. */
    if (arena && alloc_hugepages) madvise(arena, (cx_usize)ARENA_PAGES << PAGE_SHIFT, MADV_HUGEPAGE);
#endif
    page_of = (page_info*)tables;
    free_pages = (cx_u32*)(tables + (cx_usize)ARENA_PAGES * sizeof(page_info));
}

/* Room in the tables for page `n`'s entries, with the page lock held: false if the system has no
 * memory to commit for them. Linux gives a reserved range's pages as they're touched. */
static int table_room_for(cx_u32 n) {
    if (n < table_room) return 1;
#ifdef _WIN32
    if (!VirtualAlloc(page_of + table_room, TABLE_STEP * sizeof(page_info), MEM_COMMIT, PAGE_READWRITE)) return 0;
    if (!VirtualAlloc(free_pages + table_room, TABLE_STEP * sizeof(cx_u32), MEM_COMMIT, PAGE_READWRITE)) return 0;
#endif
    table_room += TABLE_STEP;
    return 1;
}

/* A page for blocks of class `c`, from the free ones, or a new one, committed; or, where no
 * range could be reserved or it's all in use, one from the system that's never given back. */
static cx_u8* take_page(unsigned c, cx_u32* number) {
    lock(&page_lock);
    if (!arena_tried) {
        arena_tried = 1;
        reserve_arena();
    }
    cx_u32 n = NO_PAGE;
    int given_back = 0;
    if (free_count) {
        n = free_pages[--free_count];
        given_back = 1;
    } else if (arena && next_page < ARENA_PAGES && table_room_for(next_page)) {
        n = next_page++;
    }
    if (n != NO_PAGE) {
        page_of[n].state = PAGE_CUTTING;
        page_of[n].cls = (cx_u8)c;
        page_of[n].cut = 0;
        page_of[n].seen = 0;
        page_of[n].holes = 0;
    }
    unlock(&page_lock);
    *number = n;
    if (n == NO_PAGE) return (cx_u8*)os_alloc(PAGE);
    cx_u8* p = arena + ((cx_usize)n << PAGE_SHIFT);
#ifdef _WIN32
    (void)given_back;
    if (!VirtualAlloc(p, PAGE, MEM_COMMIT, PAGE_READWRITE)) cx_panic_capacity();
#elif defined(__APPLE__)
    /* Counted as the program's again, as `decommit` stopped it being. */
    if (given_back) madvise(p, PAGE, MADV_FREE_REUSE);
#else
    (void)given_back;
#endif
    return p;
}

/* Gives `n` bytes at `p` back to the system, a multiple of OS_PAGE in the range; the range's
 * memory is committed again when its page is next taken. Nothing counts on what it reads as then:
 * Linux gives zeros, and macOS what was there or zeros. macOS takes the memory back, and stops
 * counting it as the program's, only for MADV_FREE_REUSABLE, as mimalloc and jemalloc use there
 * (CLX-277). */
static void decommit(cx_u8* p, cx_usize n) {
#ifdef _WIN32
    VirtualFree(p, n, MEM_DECOMMIT);
#elif defined(__APPLE__)
    madvise(p, n, MADV_FREE_REUSABLE);
#else
    madvise(p, n, MADV_DONTNEED);
#endif
}

/* Gives page `n` back to the system, and to the free pages. */
static void give_page(cx_u32 n) {
    decommit(arena + ((cx_usize)n << PAGE_SHIFT), PAGE);
    lock(&page_lock);
    page_of[n].state = PAGE_FREE;
    page_of[n].cut = 0;
    page_of[n].holes = 0;
    free_pages[free_count++] = n;
    unlock(&page_lock);
}

/* --- small blocks ----------------------------------------------------------------------- */

/* Per-thread cache of recently freed big blocks (CLX-712), checked before large_lock. */
#define TLS_LARGE_SLOTS 8
#define TLS_LARGE_MAX (512 * 1024)
#define TLS_LARGE_BYTES (2 * 1024 * 1024)
#define TLS_SPAN_SLOTS 32

typedef struct {
    void* ptr;
    cx_usize span;
} tls_large_entry;

typedef struct {
    void* ptr;
    cx_usize span;
    cx_u64 epoch;
} tls_span_entry;

/* A free block's first word points at the next one. A list's last block is remembered, so a
 * whole list moves between a thread and the shared lists in one step. Each size is cut from a
 * page of its own, from `bump` up to `end`. */
typedef struct {
    void* free[CLASSES];
    void* last[CLASSES];
    cx_u32 count[CLASSES];
    cx_u8* bump[CLASSES];
    cx_u8* end[CLASSES];
    cx_u32 page[CLASSES]; /* the page cut from, or NO_PAGE; 0 until the first */
    cx_u8 cutting[CLASSES];
    tls_large_entry large_cache[TLS_LARGE_SLOTS];
    tls_span_entry known_span[TLS_SPAN_SLOTS];
    cx_usize large_bytes;
    cx_u8 large_n;
    int known; /* asked to be told when the thread ends */
} heap;

/* A list of free blocks one thread shared, which another takes whole. */
typedef struct {
    void* head;
    void* last;
    cx_u32 count;
} batch;

/* The batches of one size that threads shared, which threads that run out take one at a time,
 * so each takes about what one gave, and none takes every free block of its size while others
 * cut new ones. Past BATCHES, a batch joins the last. */
#define BATCHES 1024

typedef struct {
    int lock;
    cx_u32 count; /* blocks in all the batches */
    cx_u32 n;
    cx_usize put; /* blocks threads have shared, ever, to tell whether a sweep can find more */
    batch* b; /* BATCHES of them, from the system when the size is first shared, as `page_of` */
} shared_list;

static _Thread_local heap tls;
static shared_list shared[CLASSES];

/* How many free blocks of each size a thread keeps before it shares them: 64 KiB of them, and
 * at least 16. With 256 KiB, Calcite's 31 chunk workers peaked at 1,204 MB generating a world,
 * and at 1,132 MB with 64 KiB, as fast; less than 64 KiB saved little more (CLX-120). */
static const cx_u32 kept[CLASSES] = {
    4096, 2730, 2048, 1365, 1024, 819, 682, 585, 512, 409, 341, 292, 256, 204, 170,
    146,  128,  102,  85,   73,  64,  51,  42,  36,  32,  25,  21,  18,  16,
    16,   16,   16,   16,   16,  16,  16,  16,  16,  16,  16,  16,
};
static cx_u32 kept_lim[CLASSES] = {
    4096, 2048, 1365, 1024, 819, 682, 585, 512, 409, 341, 292, 256, 204, 170,
    146,  128,  102,  85,   73,  64,  51,  42,  36,  32,  25,  21,  18,  16,
    16,   16,   16,   16,   16,  16,  16,  16,  16,  16,  16,  16,
};

static __attribute__((noinline, cold)) void share(heap* h, unsigned c) {
    shared_list* s = &shared[c];
    lock(&s->lock);
    if (!s->b && !(s->b = (batch*)os_try_alloc(BATCHES * sizeof(batch)))) {
        /* Giving memory back can't fail, so with none for the batches the thread keeps its blocks. */
        unlock(&s->lock);
        return;
    }
    if (s->n < BATCHES) {
        s->b[s->n].head = h->free[c];
        s->b[s->n].last = h->last[c];
        s->b[s->n].count = h->count[c];
        s->n++;
    } else {
        batch* b = &s->b[BATCHES - 1];
        *(void**)h->last[c] = b->head;
        b->head = h->free[c];
        b->count += h->count[c];
    }
    __atomic_store_n(&s->put, s->put + h->count[c], __ATOMIC_RELAXED);
    /* Atomic, since `refill` reads it without the lock to see whether to take any. */
    __atomic_store_n(&s->count, s->count + h->count[c], __ATOMIC_RELAXED);
    unlock(&s->lock);
    h->free[c] = NULL;
    h->last[c] = NULL;
    h->count[c] = 0;
}

/* Puts a block of exactly class `c`'s size on this thread's list. */
static inline void put_free(heap* h, unsigned c, void* p) {
    void* old = h->free[c];
    *(void**)p = old;
    if (__builtin_expect(!old, 0)) h->last[c] = p;
    h->free[c] = p;
    h->count[c]++;
}

/* This thread cuts no more from its page of class `c`: the page is sealed with how many blocks
 * were cut from it, and trims may give it back once they're all free. */
static void seal(heap* h, unsigned c) {
    if (!h->cutting[c]) return;
    h->cutting[c] = 0;
    cx_u32 n = h->page[c];
    if (n == NO_PAGE) return;
    cx_u8* start = arena + ((cx_usize)n << PAGE_SHIFT);
    page_of[n].cut = (cx_u16)((cx_usize)(h->bump[c] - start) / class_size(c));
    __atomic_store_n(&page_of[n].state, (cx_u8)PAGE_SEALED, __ATOMIC_RELEASE);
}

/* The system pages in a page, which a page with blocks in use can give back one by one. */
#define OS_PAGES (PAGE / OS_PAGE)

/* The system pages a block covers, as bits of a page's OS_PAGES. */
static inline cx_u32 block_span(cx_u32 i, cx_usize size) {
    cx_usize from = (cx_usize)i * size, to = from + size - 1;
    cx_u32 first = (cx_u32)(from / OS_PAGE), last = (cx_u32)(to / OS_PAGE);
    return (cx_u32)(((2ull << last) - 1) & ~((1ull << first) - 1));
}

/* Which classes a trim has the lists of: one trim at a time a class, since it counts on the
 * pages' `seen` and `holes` as it walks them; and which a trim left to it, for blocks shared
 * since it took the lists (CLX-606). */
static int trimming_class[CLASSES];
static int trim_again[CLASSES];

/* Puts the batches `b` a trim took out of `s` back under those shared since, which threads that
 * run out take first, as they're newer; past BATCHES, the rest join the oldest. With the lock
 * held. Its count is stored in order with the trim's look at `trim_again`, as the count a trim
 * that took the lists out stored is, so a trim that saw the lists empty is seen (`trim_class`). */
static void put_back(shared_list* s, batch* b, cx_u32 n, cx_u32 blocks) {
    if (n) {
        cx_u32 fit = BATCHES - s->n < n ? BATCHES - s->n : n;
        memmove(&s->b[fit], &s->b[0], (cx_usize)s->n * sizeof(batch));
        memcpy(&s->b[0], &b[n - fit], (cx_usize)fit * sizeof(batch));
        s->n += fit;
        for (cx_u32 i = 0; i < n - fit; i++) {
            batch* oldest = &s->b[0];
            *(void**)b[i].last = oldest->head;
            oldest->head = b[i].head;
            oldest->count += b[i].count;
        }
    }
    __atomic_store_n(&s->count, s->count + blocks, __ATOMIC_SEQ_CST);
}

/* For tests, through `cx_alloc_trim_test` (CLX-606): the class watched, -1 for none; whether a trim
 * of it is to wait, with its lists taken out and walked, and whether one waits; how many passes
 * trims of it have made; and in how many of its trims' scratch allocations from now one fails, as
 * when the system has no memory to give, 0 for none. */
static int watch_class = -1;
static int watch_hold;
static int watch_waiting;
static int watch_passes;
static int watch_fail_in;

/* Memory a trim of class `c` works in, or NULL where the system has none: a trim does without. */
static void* trim_scratch(unsigned c, cx_usize n) {
    if ((int)c == __atomic_load_n(&watch_class, __ATOMIC_ACQUIRE) &&
        __atomic_load_n(&watch_fail_in, __ATOMIC_ACQUIRE) &&
        __atomic_sub_fetch(&watch_fail_in, 1, __ATOMIC_ACQ_REL) == 0)
        return NULL;
    return os_try_alloc(n);
}

/* For tests: a trim of the class watched, or a step of its sweep, is a pass, and waits here where
 * it's to, with blocks taken out. */
static void watch_pass(unsigned c) {
    if ((int)c != __atomic_load_n(&watch_class, __ATOMIC_ACQUIRE)) return;
    __atomic_add_fetch(&watch_passes, 1, __ATOMIC_ACQ_REL);
    if (!__atomic_load_n(&watch_hold, __ATOMIC_ACQUIRE)) return;
    __atomic_store_n(&watch_waiting, 1, __ATOMIC_RELEASE);
    while (__atomic_load_n(&watch_hold, __ATOMIC_ACQUIRE)) {
#ifdef _WIN32
        SwitchToThread();
#else
        sched_yield();
#endif
    }
    __atomic_store_n(&watch_waiting, 0, __ATOMIC_RELEASE);
}

/* Gives back each sealed page of class `c` whose every block is in the shared lists: it takes
 * the lists out with the class's lock held, so none of those blocks can be taken while it counts
 * them, and walks them without it, so a thread that shares or runs out meanwhile doesn't wait for
 * the walk, which with millions of free blocks takes seconds (CLX-606); those blocks leave them,
 * and the rest go back. A page that still has blocks in use, but whose free blocks fill a
 * system page or more, has its free blocks mapped, and each system page that holds only free
 * blocks, or none, goes back: its blocks leave the lists as holes, which count as free when the
 * rest of the page is (CLX-119). It's for a program gone quiet: while it's busy, free blocks are
 * kept for the next ones, and `sweep_step` trims. One trim at a time a class: see `trim_class`.
 * Where the system has no memory for it to work in, it gives back less, or nothing, and leaves
 * the lists as they were. Returns the bytes given back. */
static cx_usize trim_pass(unsigned c) {
    shared_list* s = &shared[c];
    if (!__atomic_load_n(&s->count, __ATOMIC_RELAXED)) return 0;
    cx_u32 most = __atomic_load_n(&next_page, __ATOMIC_ACQUIRE);
    if (!most) return 0;
    cx_usize size = class_size(c);
    /* The pages it sees, each once; those of them that go, and those still in use that may give
     * back some of their system pages. */
    cx_usize list_bytes = pages((cx_usize)most * sizeof(cx_u32));
    /* The batches taken out, which only this trim sees till they're put back. */
    cx_usize taken_bytes = pages(BATCHES * sizeof(batch));
    cx_u32* seen = (cx_u32*)trim_scratch(c, list_bytes);
    cx_u32* part = seen ? (cx_u32*)trim_scratch(c, list_bytes) : NULL;
    batch* taken = part ? (batch*)trim_scratch(c, taken_bytes) : NULL;
    if (!taken) {
        if (part) os_free(part, list_bytes);
        if (seen) os_free(seen, list_bytes);
        return 0;
    }
    cx_u32 nseen = 0, going = 0, parts = 0;
    /* For each page in `part`, from `slot` by its number: which of its blocks are free, a bit
     * each, and which of its system pages go. */
    cx_u32* slot = NULL;
    cx_u8* free_bits = NULL;
    cx_u32* gone = NULL;
    cx_usize bits_each = (PAGE / size + 7) / 8;
    cx_usize bits_bytes = 0, gone_bytes = 0;
    cx_usize holed = 0;
    lock(&s->lock);
    cx_u32 nb = s->n;
    cx_u32 total = s->count;
    if (nb) memcpy(taken, s->b, (cx_usize)nb * sizeof(batch));
    s->n = 0;
    __atomic_store_n(&s->count, 0, __ATOMIC_SEQ_CST);
    unlock(&s->lock);
    /* Pages taken since `most` was read can have blocks in the lists by now, but are past the end
     * of `seen` and `slot`: they're left as they are, for the next trim (CLX-294). */
    for (cx_u32 i = 0; i < nb; i++) {
        for (void* q = taken[i].head; q; q = *(void**)q) {
            cx_u32 n = page_number(q);
            if (n >= most || __atomic_load_n(&page_of[n].state, __ATOMIC_ACQUIRE) != PAGE_SEALED) continue;
            if (page_of[n].seen++ == 0) seen[nseen++] = n;
        }
    }
    /* A page goes when the lists and its holes hold every block cut from it: its state says so
     * until it's given back, and every other page's count starts again at 0. */
    for (cx_u32 i = 0; i < nseen; i++) {
        cx_u32 n = seen[i];
        page_info* pi = &page_of[n];
        if (pi->cut && pi->seen + pi->holes == pi->cut) {
            pi->state = PAGE_FREE;
            seen[going++] = n;
        } else if ((cx_usize)pi->seen * size >= OS_PAGE) {
            part[parts++] = n;
        }
        pi->seen = 0;
    }
    if (parts) {
        bits_bytes = pages((cx_usize)parts * bits_each);
        gone_bytes = pages((cx_usize)parts * sizeof(cx_u32));
        slot = (cx_u32*)trim_scratch(c, list_bytes);
        free_bits = slot ? (cx_u8*)trim_scratch(c, bits_bytes) : NULL;
        gone = free_bits ? (cx_u32*)trim_scratch(c, gone_bytes) : NULL;
        /* Without the memory to map them, no page in use gives back any of its system pages. */
        if (!gone) {
            if (free_bits) os_free(free_bits, bits_bytes);
            if (slot) os_free(slot, list_bytes);
            slot = NULL;
            free_bits = NULL;
            parts = 0;
        }
    }
    if (parts) {
        for (cx_u32 k = 0; k < parts; k++) slot[part[k]] = k + 1;
        for (cx_u32 i = 0; i < nb; i++) {
            for (void* q = taken[i].head; q; q = *(void**)q) {
                cx_u32 n = page_number(q);
                if (n >= most || !slot[n]) continue;
                cx_u32 b = (cx_u32)((cx_usize)((cx_u8*)q - (arena + ((cx_usize)n << PAGE_SHIFT))) / size);
                free_bits[(cx_usize)(slot[n] - 1) * bits_each + b / 8] |= (cx_u8)(1u << (b % 8));
            }
        }
        /* A system page goes when every block cut that's on it is free; the blocks on those that
         * go become holes, all free, so no block in use is on one. */
        for (cx_u32 k = 0; k < parts; k++) {
            page_info* pi = &page_of[part[k]];
            const cx_u8* bits = free_bits + (cx_usize)k * bits_each;
            cx_u32 keep = 0;
            for (cx_u32 b = 0; b < pi->cut; b++) {
                if (!(bits[b / 8] >> (b % 8) & 1)) keep |= block_span(b, size);
            }
            /* Holes aren't in the lists, so the system pages given back before are kept as they are. */
            cx_u32 drop = ~keep & ((1u << OS_PAGES) - 1);
            gone[k] = drop;
            if (!drop) continue;
            cx_u32 holes = 0;
            for (cx_u32 b = 0; b < pi->cut; b++) {
                if (block_span(b, size) & drop) holes++;
            }
            pi->holes = (cx_u16)(pi->holes + holes);
        }
    }
    if (going || parts) {
        cx_u32 kept_batches = 0;
        total = 0;
        for (cx_u32 i = 0; i < nb; i++) {
            void* head = NULL;
            void* tail = NULL;
            cx_u32 count = 0;
            for (void* q = taken[i].head; q;) {
                void* next = *(void**)q;
                cx_u32 n = page_number(q);
                int keep = n == NO_PAGE || page_of[n].state != PAGE_FREE;
                if (keep && n < most && slot && slot[n]) {
                    cx_u32 b = (cx_u32)((cx_usize)((cx_u8*)q - (arena + ((cx_usize)n << PAGE_SHIFT))) / size);
                    keep = !(block_span(b, size) & gone[slot[n] - 1]);
                }
                if (keep) {
                    if (tail) *(void**)tail = q;
                    else head = q;
                    tail = q;
                    count++;
                }
                q = next;
            }
            if (!count) continue;
            *(void**)tail = NULL;
            taken[kept_batches].head = head;
            taken[kept_batches].last = tail;
            taken[kept_batches].count = count;
            kept_batches++;
            total += count;
        }
        nb = kept_batches;
    }
    watch_pass(c);
    lock(&s->lock);
    put_back(s, taken, nb, total);
    unlock(&s->lock);
    os_free(taken, taken_bytes);
    /* What's no longer in any list goes back: whole pages, and runs of system pages. */
    for (cx_u32 i = 0; i < going; i++) give_page(seen[i]);
    for (cx_u32 k = 0; k < parts; k++) {
        cx_u32 drop = gone[k];
        cx_u8* page = arena + ((cx_usize)part[k] << PAGE_SHIFT);
        for (cx_u32 j = 0; j < OS_PAGES;) {
            if (!(drop >> j & 1)) {
                j++;
                continue;
            }
            cx_u32 run = j;
            while (run < OS_PAGES && drop >> run & 1) run++;
            decommit(page + (cx_usize)j * OS_PAGE, (cx_usize)(run - j) * OS_PAGE);
            holed += (cx_usize)(run - j) * OS_PAGE;
            j = run;
        }
    }
    if (parts) {
        os_free(slot, list_bytes);
        os_free(free_bits, bits_bytes);
        os_free(gone, gone_bytes);
    }
    os_free(part, list_bytes);
    os_free(seen, list_bytes);
    return ((cx_usize)going << PAGE_SHIFT) + holed;
}

/* At most how many times a trim goes over a class while others leave it blocks. */
#define TRIM_PASSES 4

/* A sweep trims a class while the program's busy, a step at a time, so no thread waits for more than
 * a step, and the lists keep what others may want. It walks them twice. The first walk counts each
 * page's free blocks, and leaves them there, so by its end some may be in use again, and the count
 * says only which pages look whole. The second takes those pages' blocks out, where no thread can
 * take them, and keeps them by page, so a page whose blocks it has all of is free, and goes. The
 * rest go back, at the end, or as soon as a thread runs out of blocks of the class. */
typedef struct {
    void* head; /* its blocks taken out */
    void* last;
    cx_u32 held; /* how many */
    cx_u32 free; /* how many the first walk met */
} sweep_page;

/* A step walks about this many blocks, a few milliseconds where each is a cache miss, or gives back
 * this many pages. */
#define SWEEP_BLOCKS ((cx_u32)1 << 15)
#define SWEEP_PAGES 256u

enum { SWEEP_COUNTS, SWEEP_TAKES, SWEEP_GIVES };

/* The sweep under way, one at a time. All but `cls` is for whoever holds its class. `cls` is set by a
 * thread that has `sweep_busy` and the class, and cleared by one that has the class. */
static struct {
    unsigned cls; /* its class and 1, or 0 with none under way */
    int phase;
    int pressed;    /* started or met by a thread taking pages, which take steps of it too */
    cx_u32 most;    /* the pages it looks at are below this */
    cx_u32 whole;   /* pages that looked whole */
    cx_u32 at;      /* the batch its walk goes on from, counted from the oldest */
    cx_u32 left;    /* blocks its walk still has to see: those shared meanwhile are the next sweep's */
    cx_u32 held;    /* pages it has blocks of, in `list` */
    cx_u32 given;   /* and how many of them it has looked at to give back */
    cx_usize bytes; /* what the next three take, from the system at once */
    sweep_page* page;
    batch* taken;
    cx_u32* list;
} sweep;
static int sweep_busy;

/* Which classes an idle thread asked to have swept, and how many blocks had been shared in each when
 * its last sweep started. */
static int sweep_due[CLASSES];
static cx_usize swept[CLASSES];

/* Ends the sweep, with its class held: blocks it still has go back, about as many to a batch as a
 * thread shares. */
static void sweep_end(unsigned c) {
    shared_list* s = &shared[c];
    batch* out = sweep.taken;
    cx_u32 n = 0, blocks = 0;
    for (cx_u32 i = 0; i < sweep.held; i++) {
        sweep_page* p = &sweep.page[sweep.list[i]];
        if (!p->head) continue;
        if (n && (out[n - 1].count < kept[c] || n == BATCHES)) {
            *(void**)p->last = out[n - 1].head;
            out[n - 1].head = p->head;
            out[n - 1].count += p->held;
        } else {
            out[n].head = p->head;
            out[n].last = p->last;
            out[n++].count = p->held;
        }
        blocks += p->held;
    }
    if (n) {
        lock(&s->lock);
        put_back(s, out, n, blocks);
        unlock(&s->lock);
    }
    os_free(sweep.page, sweep.bytes);
    __atomic_store_n(&sweep.cls, 0, __ATOMIC_SEQ_CST);
}

/* Starts a sweep of class `c`, with it held, or doesn't, where the system has no memory for it. */
static void sweep_start(unsigned c) {
    shared_list* s = &shared[c];
    __atomic_store_n(&sweep_due[c], 0, __ATOMIC_SEQ_CST);
    cx_u32 most = __atomic_load_n(&next_page, __ATOMIC_ACQUIRE);
    cx_u32 blocks = __atomic_load_n(&s->count, __ATOMIC_RELAXED);
    if (!most || !blocks) return;
    cx_usize bytes = pages((cx_usize)most * (sizeof(sweep_page) + sizeof(cx_u32)) + BATCHES * sizeof(batch));
    sweep_page* page = (sweep_page*)trim_scratch(c, bytes);
    if (!page) return;
    __atomic_store_n(&swept[c], __atomic_load_n(&s->put, __ATOMIC_RELAXED), __ATOMIC_RELAXED);
    sweep.phase = SWEEP_COUNTS;
    sweep.pressed = 0;
    sweep.most = most;
    sweep.whole = sweep.at = sweep.held = sweep.given = 0;
    sweep.left = blocks;
    sweep.bytes = bytes;
    sweep.page = page;
    sweep.taken = (batch*)(page + most);
    sweep.list = (cx_u32*)(sweep.taken + BATCHES);
    __atomic_store_n(&sweep.cls, c + 1, __ATOMIC_SEQ_CST);
}

/* Puts `n` batches a walk took out back where it is in `s`, and moves it past them. Where there's no
 * room for more, they join the batch before, which it's been through, or, at the start, the end of
 * the one after, so it comes to the rest of that first. With the lock held. */
static void walked(shared_list* s, batch* b, cx_u32 n) {
    if (sweep.at > s->n) sweep.at = s->n;
    cx_u32 at = sweep.at;
    cx_u32 fit = BATCHES - s->n < n ? BATCHES - s->n : n;
    cx_u32 blocks = 0;
    memmove(&s->b[at + fit], &s->b[at], (cx_usize)(s->n - at) * sizeof(batch));
    memcpy(&s->b[at], b, (cx_usize)fit * sizeof(batch));
    s->n += fit;
    sweep.at = at + fit;
    for (cx_u32 i = 0; i < n; i++) {
        blocks += b[i].count;
        if (i < fit) continue;
        batch* into = &s->b[sweep.at ? sweep.at - 1 : 0];
        if (sweep.at) {
            *(void**)b[i].last = into->head;
            into->head = b[i].head;
        } else {
            *(void**)into->last = b[i].head;
            into->last = b[i].last;
        }
        into->count += b[i].count;
    }
    __atomic_store_n(&s->count, s->count + blocks, __ATOMIC_SEQ_CST);
}

/* Takes batches out of `s` for the sweep to walk, up to `room` blocks or one batch, and no more than
 * SWEEP_BLOCKS of that one, the rest of which goes back at once. Returns how many. */
static cx_u32 walk_takes(shared_list* s, cx_u32 room) {
    batch* taken = sweep.taken;
    cx_u32 n = 0, blocks = 0;
    lock(&s->lock);
    if (sweep.at > s->n) sweep.at = s->n;
    cx_u32 at = sweep.at;
    while (at + n < s->n && (!n || blocks + s->b[at + n].count <= room)) {
        taken[n] = s->b[at + n];
        blocks += taken[n++].count;
    }
    memmove(&s->b[at], &s->b[at + n], (cx_usize)(s->n - at - n) * sizeof(batch));
    s->n -= n;
    __atomic_store_n(&s->count, s->count - blocks, __ATOMIC_SEQ_CST);
    unlock(&s->lock);
    if (n == 1 && blocks > SWEEP_BLOCKS) {
        void* q = taken[0].head;
        for (cx_u32 i = 1; i < SWEEP_BLOCKS; i++) q = *(void**)q;
        batch rest = {*(void**)q, taken[0].last, blocks - SWEEP_BLOCKS};
        *(void**)q = NULL;
        taken[0].last = q;
        taken[0].count = SWEEP_BLOCKS;
        lock(&s->lock);
        if (sweep.at > s->n) sweep.at = s->n;
        batch* next = &s->b[sweep.at];
        if (s->n < BATCHES) {
            memmove(next + 1, next, (cx_usize)(s->n - sweep.at) * sizeof(batch));
            *next = rest;
            s->n++;
        } else {
            /* Others shared meanwhile, so it joins the batch the walk comes to next. */
            if (sweep.at == s->n) next--;
            *(void**)rest.last = next->head;
            next->head = rest.head;
            next->count += rest.count;
        }
        __atomic_store_n(&s->count, s->count + rest.count, __ATOMIC_SEQ_CST);
        unlock(&s->lock);
    }
    return n;
}

/* Counts the free blocks of the pages in the `n` batches taken out. */
static void walk_counts(cx_u32 n) {
    for (cx_u32 i = 0; i < n; i++) {
        for (void* q = sweep.taken[i].head; q; q = *(void**)q) {
            cx_u32 k = page_number(q);
            if (k >= sweep.most || __atomic_load_n(&page_of[k].state, __ATOMIC_ACQUIRE) != PAGE_SEALED) continue;
            if (++sweep.page[k].free + page_of[k].holes == page_of[k].cut) sweep.whole++;
        }
    }
}

/* Keeps the blocks of pages that looked whole from the `n` batches taken out, and returns how many
 * batches the others leave. */
static cx_u32 walk_keeps(cx_u32 n) {
    batch* taken = sweep.taken;
    cx_u32 out = 0;
    for (cx_u32 i = 0; i < n; i++) {
        batch b = {NULL, NULL, 0};
        for (void* q = taken[i].head; q;) {
            void* next = *(void**)q;
            cx_u32 k = page_number(q);
            sweep_page* p = k < sweep.most ? &sweep.page[k] : NULL;
            if (p && p->free && p->free + page_of[k].holes >= page_of[k].cut) {
                if (!p->head) {
                    p->last = q;
                    sweep.list[sweep.held++] = k;
                }
                *(void**)q = p->head;
                p->head = q;
                p->held++;
            } else {
                if (b.last) *(void**)b.last = q;
                else b.head = q;
                b.last = q;
                b.count++;
            }
            q = next;
        }
        if (!b.count) continue;
        *(void**)b.last = NULL;
        taken[out++] = b;
    }
    return out;
}

/* The next step of the sweep, with its class held. A small class is done in one. Returns how much it
 * did, out of SWEEP_BLOCKS: what a page takes to give back counts as some blocks. */
static cx_u32 sweep_goes_on(unsigned c) {
    shared_list* s = &shared[c];
    cx_u32 room = SWEEP_BLOCKS;
    int seen = 0;
    while (sweep.phase != SWEEP_GIVES) {
        cx_u32 n = sweep.left ? walk_takes(s, room < sweep.left ? room : sweep.left) : 0;
        if (!seen) watch_pass(c);
        seen = 1;
        if (!n) {
            if (sweep.phase == SWEEP_COUNTS && !sweep.whole) {
                sweep_end(c);
                return SWEEP_BLOCKS - room;
            }
            sweep.phase++;
            sweep.at = 0;
            sweep.left = __atomic_load_n(&s->count, __ATOMIC_RELAXED);
            continue;
        }
        cx_u32 blocks = 0;
        for (cx_u32 i = 0; i < n; i++) blocks += sweep.taken[i].count;
        if (sweep.phase == SWEEP_COUNTS) walk_counts(n);
        else n = walk_keeps(n);
        lock(&s->lock);
        walked(s, sweep.taken, n);
        unlock(&s->lock);
        sweep.left -= blocks < sweep.left ? blocks : sweep.left;
        if (blocks >= room) return SWEEP_BLOCKS;
        room -= blocks;
    }
    cx_u32 gone = 0;
    for (; sweep.given < sweep.held; sweep.given++) {
        cx_u32 k = sweep.list[sweep.given];
        if (sweep.page[k].held + page_of[k].holes != page_of[k].cut) continue;
        if (gone == SWEEP_PAGES) return SWEEP_BLOCKS;
        gone++;
        sweep.page[k].head = NULL;
        give_page(k);
    }
    sweep_end(c);
    return SWEEP_BLOCKS - room + gone * (SWEEP_BLOCKS / SWEEP_PAGES);
}

/* Takes the next step of the sweep under way, or starts one of class `c`. Leaves it where another
 * thread is taking one, or trims the class: that one looks at `trim_again` once it's done. Returns
 * how much it did, out of SWEEP_BLOCKS, which it is too where another thread is taking one. */
static cx_u32 sweep_step(unsigned c, int pressed) {
    if (!arena || CX_PROBED(LOCKS, __atomic_exchange_n(&sweep_busy, 1, __ATOMIC_SEQ_CST))) return SWEEP_BLOCKS;
    cx_u32 did = 0;
    unsigned under_way = __atomic_load_n(&sweep.cls, __ATOMIC_SEQ_CST);
    if (under_way) c = under_way - 1;
    __atomic_store_n(&trim_again[c], 1, __ATOMIC_SEQ_CST);
    if (CX_PROBED(LOCKS, __atomic_exchange_n(&trimming_class[c], 1, __ATOMIC_SEQ_CST))) {
        __atomic_store_n(&sweep_due[c], 0, __ATOMIC_SEQ_CST);
    } else {
        CX_CRIT_ENTER();
        /* A trim of the class can have ended it since. */
        if (__atomic_load_n(&sweep.cls, __ATOMIC_SEQ_CST) == under_way) {
            if (!under_way) sweep_start(c);
            if (__atomic_load_n(&sweep.cls, __ATOMIC_SEQ_CST)) {
                if (pressed) __atomic_store_n(&sweep.pressed, 1, __ATOMIC_RELAXED);
                did = sweep_goes_on(c);
            }
        }
        __atomic_store_n(&trimming_class[c], 0, __ATOMIC_SEQ_CST);
        CX_CRIT_LEAVE();
    }
    __atomic_store_n(&sweep_busy, 0, __ATOMIC_SEQ_CST);
    return did;
}

/* A thread has run out of blocks of class `c`, and the lists have none: where a sweep has some, it
 * ends, and gives them back. Returns whether it did. */
static __attribute__((noinline, cold)) int sweep_lets_go(unsigned c) {
    if (CX_PROBED(LOCKS, __atomic_exchange_n(&trimming_class[c], 1, __ATOMIC_SEQ_CST))) return 0;
    CX_CRIT_ENTER();
    int has = __atomic_load_n(&sweep.cls, __ATOMIC_SEQ_CST) == c + 1 && sweep.held;
    if (has) sweep_end(c);
    __atomic_store_n(&trimming_class[c], 0, __ATOMIC_SEQ_CST);
    CX_CRIT_LEAVE();
    return has;
}

/* Trims all of class `c` at once (see `trim_pass`), one trim at a time: many threads that trim
 * together would each walk the same blocks (CLX-606). It waits for one that has the class, however
 * empty the class looks, as the lists one has taken out do, and ends a sweep of it. A thread that
 * goes idle leaves the class to this, and says so before it looks, and this looks after it lets the
 * class go, so one of them sees the other. Holding a class is as holding a lock: a panic meanwhile
 * can't be caught, as the class would stay held (CLX-535). */
static cx_usize trim_class(unsigned c) {
    if (!arena) return 0;
    while (CX_PROBED(LOCKS, __atomic_exchange_n(&trimming_class[c], 1, __ATOMIC_SEQ_CST))) {
#ifdef _WIN32
        SwitchToThread();
#else
        sched_yield();
#endif
    }
    CX_CRIT_ENTER();
    cx_usize bytes = 0;
    for (int pass = 1;; pass++) {
        if (__atomic_load_n(&sweep.cls, __ATOMIC_SEQ_CST) == c + 1) sweep_end(c);
        __atomic_store_n(&trim_again[c], 0, __ATOMIC_SEQ_CST);
        bytes += trim_pass(c);
        __atomic_store_n(&trimming_class[c], 0, __ATOMIC_SEQ_CST);
        CX_CRIT_LEAVE();
        if (pass == TRIM_PASSES || !__atomic_load_n(&trim_again[c], __ATOMIC_SEQ_CST)) return bytes;
        if (CX_PROBED(LOCKS, __atomic_exchange_n(&trimming_class[c], 1, __ATOMIC_SEQ_CST))) return bytes;
        CX_CRIT_ENTER();
    }
}

/* How often a thread taking a page trims: after this many pages, 64 MiB, and then only the class
 * whose shared lists hold the most, if that's at least 16 MiB. The sweep it starts goes on each
 * SWEEP_EVERY pages from then, so it's done before much more is taken. */
#define TRIM_EVERY 1024
#define SWEEP_EVERY 8
#define TRIM_AT ((cx_usize)16 << 20)

static cx_u32 trimming_now = 0;

static void trim_some(void) {
    unsigned most = 0;
    cx_usize bytes = 0;
    for (unsigned c = 0; c < CLASSES; c++) {
        cx_usize b = (cx_usize)__atomic_load_n(&shared[c].count, __ATOMIC_RELAXED) * class_size(c);
        if (b > bytes) {
            bytes = b;
            most = c;
        }
    }
    if (bytes >= TRIM_AT) (void)sweep_step(most, 1);
}

static void purge_now(void);

/* A new page to cut class `c` from; the one cut from before is sealed. Now and then the small
 * sizes are trimmed, and the cached big blocks due give back their pages, for a program that's
 * gone on to small blocks only. */
static void new_page(heap* h, unsigned c) {
    seal(h, c);
    cx_u32 taken = __atomic_add_fetch(&taken_since_trim, 1, __ATOMIC_RELAXED);
    if (taken >= TRIM_EVERY) {
        __atomic_store_n(&taken_since_trim, 0, __ATOMIC_RELAXED);
        if (!CX_PROBED(LOCKS, __atomic_exchange_n(&trimming_now, 1, __ATOMIC_ACQ_REL))) {
            trim_some();
            purge_now();
            __atomic_store_n(&trimming_now, 0, __ATOMIC_RELEASE);
        }
    } else if (taken % SWEEP_EVERY == 0) {
        unsigned under_way = __atomic_load_n(&sweep.cls, __ATOMIC_RELAXED);
        if (under_way && __atomic_load_n(&sweep.pressed, __ATOMIC_RELAXED)) (void)sweep_step(under_way - 1, 1);
    }
    cx_u32 n;
    cx_u8* p = take_page(c, &n);
    h->page[c] = n;
    h->cutting[c] = 1;
    h->bump[c] = p;
    h->end[c] = p + PAGE / class_size(c) * class_size(c);
}

static void flush_tls_large(heap* h);

/* When a thread ends, its pages are sealed and its free blocks go to the shared lists. */
static void give_back(heap* h) {
    for (unsigned c = 0; c < CLASSES; c++) {
        seal(h, c);
        h->bump[c] = h->end[c] = NULL;
        if (h->free[c]) share(h, c);
    }
    flush_tls_large(h);
}

/* Set as the process exits: a thread that ends then gives nothing back. */
static int exiting;

#ifdef _WIN32
static DWORD fls_index = FLS_OUT_OF_INDEXES;
/* As the process exits, Windows kills its other threads wherever they are, maybe holding a shared
 * list's lock, then runs this for the thread exiting it: giving back would take that lock and
 * spin forever. What it would give back goes with the process, so it gives back nothing once
 * the loader's shutting down, or the C runtime's exiting. */
typedef BOOLEAN(NTAPI* shutdown_check)(void);
static shutdown_check shutting_down;
static void NTAPI thread_ends(void* h) {
    if (!h || __atomic_load_n(&exiting, __ATOMIC_ACQUIRE)) return;
    if (shutting_down && shutting_down()) return;
    give_back((heap*)h);
}
#elif defined(__APPLE__)
/* macOS keeps a thread's _Thread_local variables, `tls` among them, in memory that dyld frees in
 * a pthread key destructor of its own, which runs before one this file would make: giving back
 * from there read the freed heap, and once malloc had reused it, shared garbage as free blocks,
 * which crashed the next thread to take them, or died in `seal` itself (CLX-294). What `_tlv_atexit` is given runs before that memory goes, as C++'s thread_local
 * destructors do. The main thread's runs as the process exits, when what it would give back
 * goes with the process, as on Linux, where it doesn't run at all. */
extern void _tlv_atexit(void (*fn)(void*), void* arg);
static void thread_ends(void* h) {
    if (h && !pthread_main_np() && !__atomic_load_n(&exiting, __ATOMIC_ACQUIRE)) give_back((heap*)h);
}
#else
static pthread_key_t key;
static int key_ready;
static void thread_ends(void* h) {
    if (!h || __atomic_load_n(&exiting, __ATOMIC_ACQUIRE)) return;
    give_back((heap*)h);
}
#endif

static void note_exit(void) {
    __atomic_store_n(&exiting, 1, __ATOMIC_RELEASE);
#ifdef _WIN32
    DWORD idx = __atomic_exchange_n(&fls_index, FLS_OUT_OF_INDEXES, __ATOMIC_ACQ_REL);
    if (idx != FLS_OUT_OF_INDEXES) FlsFree(idx);
#elif !defined(__APPLE__)
    if (__atomic_exchange_n(&key_ready, 0, __ATOMIC_ACQ_REL)) pthread_key_delete(key);
#endif
}

static int ready_lock, ready;

static void know(heap* h) {
    h->known = 1;
    if (!__atomic_load_n(&ready, __ATOMIC_ACQUIRE)) {
        lock(&ready_lock);
        if (!ready) {
            atexit(note_exit);
#ifdef _WIN32
            HMODULE ntdll = GetModuleHandleW(L"ntdll.dll");
            if (ntdll) shutting_down = (shutdown_check)(void*)GetProcAddress(ntdll, "RtlDllShutdownInProgress");
            __atomic_store_n(&fls_index, FlsAlloc(thread_ends), __ATOMIC_RELEASE);
#elif !defined(__APPLE__)
            if (pthread_key_create(&key, thread_ends) == 0) {
                __atomic_store_n(&key_ready, 1, __ATOMIC_RELEASE);
            }
#endif
            __atomic_store_n(&ready, 1, __ATOMIC_RELEASE);
        }
        unlock(&ready_lock);
    }
#ifdef _WIN32
    DWORD idx = __atomic_load_n(&fls_index, __ATOMIC_ACQUIRE);
    if (idx != FLS_OUT_OF_INDEXES) FlsSetValue(idx, h);
#elif defined(__APPLE__)
    _tlv_atexit(thread_ends, h);
#else
    if (__atomic_load_n(&key_ready, __ATOMIC_ACQUIRE)) pthread_setspecific(key, h);
#endif
}

/* This thread has no free block of class `c`: take a batch of the shared ones, or cut a new one. */
static __attribute__((noinline, cold)) void* refill(heap* h, unsigned c) {
    if (!h->known) know(h);
    shared_list* s = &shared[c];
again:
    if (__atomic_load_n(&s->count, __ATOMIC_RELAXED)) {
        lock(&s->lock);
        void* p = NULL;
        if (s->n) {
            batch b = s->b[--s->n];
            p = b.head;
            h->free[c] = *(void**)p;
            h->last[c] = h->free[c] ? b.last : NULL;
            h->count[c] = b.count - 1;
            __atomic_store_n(&s->count, s->count - b.count, __ATOMIC_RELAXED);
        }
        unlock(&s->lock);
        if (p) return p;
    }
    if (__builtin_expect(__atomic_load_n(&sweep.cls, __ATOMIC_RELAXED) == c + 1, 0) && sweep_lets_go(c)) goto again;
    cx_usize size = class_size(c);
    if ((cx_usize)(h->end[c] - h->bump[c]) < size) new_page(h, c);
    void* p = h->bump[c];
    h->bump[c] += size;
    return p;
}

/* --- big blocks ------------------------------------------------------------------------- */

/* A cached block's first bytes: the next one of its size, newest first, when it was cached,
 * whether its pages after the first went back to the system, and its size. */
typedef struct cache_link {
    struct cache_link* next;
    cx_u64 at;
    cx_u32 purged;
    cx_u32 cls;
} cache_link;

/* Milliseconds from some fixed time, cheaply: Windows' tick count, which moves in steps of about
 * 16, or the coarse monotonic clock elsewhere. */
static cx_u64 now_ms(void) {
#ifdef _WIN32
    return GetTickCount64();
#else
    struct timespec t;
#ifdef CLOCK_MONOTONIC_COARSE
    clock_gettime(CLOCK_MONOTONIC_COARSE, &t);
#else
    clock_gettime(CLOCK_MONOTONIC, &t);
#endif
    return (cx_u64)t.tv_sec * 1000 + (cx_u64)t.tv_nsec / 1000000;
#endif
}

/* A big block's span is what the system holds for it, which can be more than the size its owner
 * knows: a list that grew into a bigger block than it asked for, or took one from the cache that
 * was bigger. So each one's span is kept here, by its address, from when the system gives it out
 * to when it takes it back, under large_lock with the cache (CLX-264). */
static int large_lock;
static cache_link* large_free[LARGE_CLASSES];
static cx_usize cached;
/* The sizes that a block was taken from the cache at. */
static cx_u8 taken_again[LARGE_CLASSES];
/* When the cached block that's kept its pages longest is due to give them back, or never. */
static cx_u64 purge_due = (cx_u64)-1;

static void** span_key;
static cx_usize* span_size;
static cx_usize span_cap, span_used;
static cx_u64 span_epoch = 1;
#define SPAN_GONE ((void*)1)

/* A free or a growth of a big block the table doesn't have: a bug in the compiler or here. */
static CX_COLD __attribute__((noreturn)) void span_lost(void) {
    fputs("calx: a big block the allocator doesn't know was freed or grown; this is a bug in calx, please report it\n",
          stderr);
    fflush(stderr);
    cx_looks_end();
    _Exit(102);
}

static inline cx_usize span_slot(const void* p, cx_usize cap) {
    return (cx_usize)(((cx_u64)(cx_usize)p >> 12) * 0x9E3779B97F4A7C15ull >> 20) & (cap - 1);
}

/* The span of `p`, which must be a big block the system gave out. Under large_lock. */
static cx_usize span_of(const void* p) {
    for (cx_usize i = span_slot(p, span_cap);; i = (i + 1) & (span_cap - 1)) {
        if (span_key[i] == p) return span_size[i];
        if (!span_key[i]) span_lost();
    }
}

static void span_put(void* p, cx_usize size);

/* Doubles the table, without the slots of blocks gone. Under large_lock. */
static void span_grow(void) {
    void** keys = span_key;
    cx_usize* sizes = span_size;
    cx_usize cap = span_cap;
    span_cap = cap ? cap * 2 : 1024;
    while (span_used * 2 >= span_cap) span_cap *= 2;
    span_key = (void**)os_alloc(span_cap * sizeof(void*));
    span_size = (cx_usize*)os_alloc(span_cap * sizeof(cx_usize));
    span_used = 0;
    for (cx_usize i = 0; i < cap; i++) {
        if (keys[i] && keys[i] != SPAN_GONE) span_put(keys[i], sizes[i]);
    }
    if (cap) {
        os_free(keys, cap * sizeof(void*));
        os_free(sizes, cap * sizeof(cx_usize));
    }
}

/* Notes `p`'s span, or changes it. Under large_lock. */
static void span_put(void* p, cx_usize size) {
    if ((span_used + 1) * 2 > span_cap) span_grow();
    cx_usize gone = (cx_usize)-1;
    for (cx_usize i = span_slot(p, span_cap);; i = (i + 1) & (span_cap - 1)) {
        if (span_key[i] == p) {
            if (span_size[i] != size) __atomic_fetch_add(&span_epoch, 1, __ATOMIC_RELEASE);
            span_size[i] = size;
            return;
        }
        if (span_key[i] == SPAN_GONE && gone == (cx_usize)-1) gone = i;
        if (!span_key[i]) {
            if (gone != (cx_usize)-1) {
                i = gone;
            } else {
                span_used++;
            }
            span_key[i] = p;
            span_size[i] = size;
            return;
        }
    }
}

/* Forgets `p`, which the system takes back. Under large_lock. */
static void span_drop(const void* p) {
    for (cx_usize i = span_slot(p, span_cap);; i = (i + 1) & (span_cap - 1)) {
        if (span_key[i] == p) {
            span_key[i] = SPAN_GONE;
            __atomic_fetch_add(&span_epoch, 1, __ATOMIC_RELEASE);
            return;
        }
        if (!span_key[i]) span_lost();
    }
}

/* The bytes the system holds for a big block of `n`: its size's, or a huge one's pages. */
static inline cx_usize large_span(cx_usize n) { return n > HUGE_BLOCK ? pages(n) : large_size(large_class(n)); }

/* A block from the cache whose span is size `c`'s or up to `more` sizes bigger, taken out of it,
 * with its span in `*span` and whether its pages went back to the system in `*purged`; or NULL.
 * Under large_lock. */
static void* take_cached(unsigned c, unsigned more, cx_usize* span, int* purged) {
    unsigned last = c + more < LARGE_CLASSES ? c + more : LARGE_CLASSES - 1;
    for (unsigned k = c; k <= last; k++) {
        cache_link* b = large_free[k];
        if (b) {
            __atomic_store_n(&large_free[k], b->next, __ATOMIC_RELAXED);
            cached -= large_size(k);
            taken_again[k] = 1;
            *span = large_size(k);
            *purged = (int)b->purged;
            return b;
        }
    }
    return NULL;
}

/* The part of a cached block of `span` bytes whose pages go back to the system: all but its first
 * page, which holds its link, in whole pages. */
static inline cx_usize purge_end(cx_usize span) { return span & ~(OS_PAGE - 1); }

/* The pages a cached block gave back, taken again for the block's new owner. Linux gives them as
 * zeros as they're touched; Windows must commit them, and macOS count them as the program's. */
static void recommit(void* p, cx_usize span) {
    cx_usize end = purge_end(span);
    if (end <= OS_PAGE) return;
#ifdef _WIN32
    if (!VirtualAlloc((cx_u8*)p + OS_PAGE, end - OS_PAGE, MEM_COMMIT, PAGE_READWRITE)) cx_panic_capacity();
#elif defined(__APPLE__)
    madvise((cx_u8*)p + OS_PAGE, end - OS_PAGE, MADV_FREE_REUSE);
#else
    (void)p;
#endif
}

/* Gives `p`, whose span is `span`, to the cache at time `now`, or back to the system once the
 * cache is full. Under large_lock; returns the block for the system to take back, after the lock,
 * or NULL. */
static void* keep_block(void* p, cx_usize span, cx_u64 now) {
    alloc_cfg_init();
    if (span <= HUGE_BLOCK && cached + span <= alloc_cache_max) {
        unsigned c = large_class(span);
        cache_link* b = (cache_link*)p;
        b->next = large_free[c];
        b->at = now;
        b->purged = 0;
        b->cls = c;
        __atomic_store_n(&large_free[c], b, __ATOMIC_RELAXED);
        cached += span;
        if (now + alloc_purge_ms < purge_due) __atomic_store_n(&purge_due, now + alloc_purge_ms, __ATOMIC_RELAXED);
        return NULL;
    }
    span_drop(p);
    return p;
}

/* Blocks a growing one took from the cache that have a MiB or more past the size asked for, with
 * that size and when it was asked for. Such a block can be 16 times as big, and one that lives long
 * would hold all of its pages for as long, whatever was in them: a server's list of 3 MB held the 32
 * MiB a file had been read into at its start. One that's kept its size for PURGE_MS gives back what's
 * past it and is a block of that size from then on. In a loop that builds and drops, blocks are
 * freed long before that, and keep their pages. Under large_lock; where all are in use, a block
 * keeps its pages, as it did before. */
#define ROOM_MIN ((cx_usize)1 << 20)
#define ROOMY 32
static struct {
    void* p;
    cx_usize want;
    cx_u64 at;
} roomy[ROOMY];
static unsigned roomy_n;

static void roomy_note(void* p, cx_usize want, cx_u64 now) {
    alloc_cfg_init();
    if (roomy_n == ROOMY) return;
    roomy[roomy_n].p = p;
    roomy[roomy_n].want = want;
    roomy[roomy_n].at = now;
    roomy_n++;
    if (now + alloc_purge_ms < purge_due) __atomic_store_n(&purge_due, now + alloc_purge_ms, __ATOMIC_RELAXED);
}

/* `p` is freed, moves, or asks for more of its room: it's noted again if there's still enough past that. */
static void roomy_forget(const void* p) {
    for (unsigned i = 0; i < roomy_n; i++) {
        if (roomy[i].p == p) {
            roomy[i] = roomy[--roomy_n];
            return;
        }
    }
}

/* What's past the first `want` bytes of a block of `span` goes back to the system, in whole pages. */
static void drop_room(cx_u8* p, cx_usize want, cx_usize span) {
    cx_usize from = pages(want);
    if (from >= span) return;
#ifdef _WIN32
    /* The addresses stay the block's, so it can grow into them again (`grow_in_place`). */
    VirtualFree(p + from, span - from, MEM_DECOMMIT);
#else
    munmap(p + from, span - from);
#endif
}

/* Each cached block that's kept its pages PURGE_MS gives them back, and each block in use what it
 * has past its size (`roomy`). The due ones leave the cache while their pages go, outside the
 * lock, so nothing takes one meanwhile, and come back to it after. Out of line, as it's seldom
 * run. */
static __attribute__((cold, noinline)) void purge_blocks(cx_u64 now) {
    alloc_cfg_init();
    cache_link* due = NULL;
    cx_u64 next = (cx_u64)-1;
    lock(&large_lock);
    if (now >= purge_due) {
        /* With the lock held, as its owner may free or grow it at any time. There are few of them, and
         * each gives back its room once. */
        for (unsigned i = 0; i < roomy_n;) {
            if (roomy[i].at + alloc_purge_ms <= now) {
                void* p = roomy[i].p;
                cx_usize want = roomy[i].want, span = span_of(p);
                roomy[i] = roomy[--roomy_n];
                drop_room((cx_u8*)p, want, span);
                span_put(p, want);
            } else {
                if (roomy[i].at + alloc_purge_ms < next) next = roomy[i].at + alloc_purge_ms;
                i++;
            }
        }
        for (unsigned c = 0; c < LARGE_CLASSES; c++) {
            cache_link** at = &large_free[c];
            while (*at) {
                cache_link* b = *at;
                if (!b->purged && b->at + alloc_purge_ms <= now) {
                    *at = b->next;
                    b->next = due;
                    due = b;
                    cached -= large_size(c);
                } else {
                    if (!b->purged && b->at + alloc_purge_ms < next) next = b->at + alloc_purge_ms;
                    at = &b->next;
                }
            }
        }
        __atomic_store_n(&purge_due, next, __ATOMIC_RELAXED);
    }
    unlock(&large_lock);
    if (!due) return;
    for (cache_link* b = due; b; b = b->next) {
        cx_usize end = purge_end(large_size(b->cls));
        if (end > OS_PAGE) decommit((cx_u8*)b + OS_PAGE, end - OS_PAGE);
    }
    /* Each goes back at the end of its list, after the blocks that kept their pages, so those are
     * taken first. */
    lock(&large_lock);
    while (due) {
        cache_link* b = due;
        due = b->next;
        b->purged = 1;
        b->next = NULL;
        cache_link** at = &large_free[b->cls];
        while (*at) at = &(*at)->next;
        *at = b;
        cached += large_size(b->cls);
    }
    unlock(&large_lock);
}

/* The cached blocks due give back their pages, if any are due at `now`. */
static inline void purge_cache(cx_u64 now) {
    if (now >= __atomic_load_n(&purge_due, __ATOMIC_RELAXED)) purge_blocks(now);
}

static __attribute__((noinline)) void purge_now(void) { purge_cache(now_ms()); }

/* A fresh block takes a cached one of its size or up to three sizes bigger, at most three-quarters
 * bigger, or one the system gives. A cached block is memory the program holds already, so one
 * that's a little big costs nothing, where a new one adds to it: a table's arrays from an earlier
 * phase of the program serve the next phase's, whose sizes are seldom the same (CLX-318). More
 * than three sizes up, a small block takes one a bigger block would have, which then comes from
 * the system. So one up to CUT_SIZES bigger that still has its pages is cut down: the block keeps
 * the pages it needs, already there, and the rest go back to the system now, not after PURGE_MS
 * with new pages taken meanwhile. A size that a cached block was taken for before is left whole:
 * whatever asked again, such as a loop, will likely ask once more. Out of line, as large_release
 * is, so cx_alloc and cx_free stay small enough to go inside the loops that call them: a big
 * block costs far more than the call. */
static inline cx_usize tls_span_slot(const void* p) {
    return (((cx_usize)p >> 13) ^ ((cx_usize)p >> 20)) & (TLS_SPAN_SLOTS - 1);
}

static inline void tls_span_note(heap* h, void* p, cx_usize span) {
    if (!p || span > TLS_LARGE_MAX) return;
    cx_usize slot = tls_span_slot(p);
    h->known_span[slot].ptr = p;
    h->known_span[slot].span = span;
    h->known_span[slot].epoch = __atomic_load_n(&span_epoch, __ATOMIC_ACQUIRE);
}

static void flush_tls_large(heap* h) {
    if (!h->large_n) return;
    tls_large_entry local[TLS_LARGE_SLOTS];
    cx_u8 n = h->large_n;
    for (cx_u8 i = 0; i < n; i++) local[i] = h->large_cache[i];
    h->large_n = 0;
    h->large_bytes = 0;
    cx_u64 now = now_ms();
    void* gone[TLS_LARGE_SLOTS];
    cx_usize gone_span[TLS_LARGE_SLOTS];
    cx_u8 ng = 0;
    lock(&large_lock);
    for (cx_u8 i = 0; i < n; i++) {
        void* g = keep_block(local[i].ptr, local[i].span, now);
        if (g) {
            gone[ng] = g;
            gone_span[ng] = local[i].span;
            ng++;
        }
    }
    unlock(&large_lock);
    for (cx_u8 i = 0; i < ng; i++) os_free(gone[i], gone_span[i]);
    purge_cache(now);
}

#define CUT_SIZES 7
static __attribute__((noinline, cold)) void* large_alloc(cx_usize n) {
    cx_usize span = large_span(n);
    heap* h = &tls;
    if (span <= TLS_LARGE_MAX && h->large_n) {
        cx_usize max_span = span + (span >> 1) + (span >> 2);
        int best = -1;
        cx_usize best_span = (cx_usize)-1;
        for (int i = 0; i < (int)h->large_n; i++) {
            cx_usize es = h->large_cache[i].span;
            if (es >= span && es <= max_span && es < best_span) {
                best = i;
                best_span = es;
            }
        }
        if (best >= 0) {
            void* p = h->large_cache[best].ptr;
            cx_u8 last = (cx_u8)(h->large_n - 1);
            h->large_cache[best] = h->large_cache[last];
            h->large_n = last;
            h->large_bytes -= best_span;
            tls_span_note(h, p, best_span);
            return p;
        }
    }
    void* p = NULL;
    int purged = 0;
    cx_u64 now = now_ms();
    lock(&large_lock);
    if (n <= HUGE_BLOCK) p = take_cached(large_class(n), 3, &span, &purged);
    if (!p && n <= HUGE_BLOCK) {
        unsigned c = large_class(n);
        for (unsigned k = c + 4; k <= c + CUT_SIZES && k < LARGE_CLASSES; k++) {
            /* Those that gave their pages back are last in their list. */
            if (taken_again[k] || !large_free[k] || large_free[k]->purged) continue;
            cx_usize had;
            p = take_cached(k, 0, &had, &purged);
            taken_again[k] = 0;
            span_put(p, span);
            unlock(&large_lock);
            drop_room((cx_u8*)p, span, had);
            purge_cache(now);
            tls_span_note(h, p, span);
            return p;
        }
    }
    unlock(&large_lock);
    purge_cache(now);
    if (p) {
        if (purged) recommit(p, span);
        tls_span_note(h, p, span);
        return p;
    }
    p = os_alloc(span);
    lock(&large_lock);
    span_put(p, span);
    unlock(&large_lock);
    tls_span_note(h, p, span);
    return p;
}

static __attribute__((noinline, cold)) void large_release(void* p, cx_usize n) {
    (void)n;
    heap* h = &tls;
    cx_usize slot = tls_span_slot(p);
    cx_u64 cur_epoch = __atomic_load_n(&span_epoch, __ATOMIC_ACQUIRE);
    if (h->known_span[slot].ptr == p && h->known_span[slot].epoch == cur_epoch) {
        cx_usize span = h->known_span[slot].span;
        h->known_span[slot].ptr = NULL;
        if (span <= TLS_LARGE_MAX && h->large_n < TLS_LARGE_SLOTS && h->large_bytes + span <= TLS_LARGE_BYTES) {
            if (!h->known) know(h);
            h->large_cache[h->large_n].ptr = p;
            h->large_cache[h->large_n].span = span;
            h->large_n++;
            h->large_bytes += span;
            return;
        }
        cx_u64 now = now_ms();
        lock(&large_lock);
        void* gone = keep_block(p, span, now);
        unlock(&large_lock);
        if (gone) os_free(gone, span);
        purge_cache(now);
        return;
    }
    cx_u64 now = now_ms();
    lock(&large_lock);
    cx_usize span = span_of(p);
    roomy_forget(p);
    void* gone = keep_block(p, span, now);
    unlock(&large_lock);
    if (gone) os_free(gone, span);
    purge_cache(now);
}

#ifdef _WIN32
/* Commits the pages from `have` to `want` bytes into `p`, if they're the rest of its reservation
 * and not in use. */
static int grow_in_place(cx_u8* p, cx_usize have, cx_usize want) {
    MEMORY_BASIC_INFORMATION m;
    if (!VirtualQuery(p + have, &m, sizeof m)) return 0;
    if (m.AllocationBase != p || m.State != MEM_RESERVE || m.RegionSize < want - have) return 0;
    return VirtualAlloc(p + have, want - have, MEM_COMMIT, PAGE_READWRITE) != NULL;
}
#endif

/* A big block that grows, to `n` bytes from `old`, with its first `keep` bytes (CLX-264). Every
 * block it grew out of waited in the cache for the next of its size, once, so a string built and
 * dropped over and over held itself and one block of each size it grew through, twice what it
 * needed. Now, in this order:
 *
 * - A block whose span already holds `n` stays as it is.
 * - A cached block up to 16 times bigger is taken, and this one goes to the cache: its pages are
 *   there already, so the copy costs less than the system's first touch of new ones, and the
 *   blocks a loop builds and drops go round the same few, which settle at the sizes it needs. One
 *   that stays gives back what it has no use for (`roomy`).
 * - Otherwise it grows where it is: Linux moves its pages with mremap, without a copy, and on
 *   Windows it commits more of its reservation, which a block that had to move has room in for
 *   three more doublings. */
static void* large_grow(void* p, cx_usize old, cx_usize n, cx_usize keep) {
    cx_usize want = large_span(n);
    lock(&large_lock);
    cx_usize have = span_of(p);
    roomy_forget(p);
    if (have >= want) {
        if (have - want >= ROOM_MIN) roomy_note(p, want, now_ms());
        unlock(&large_lock);
        return p;
    }
    cx_usize got = 0;
    int purged = 0;
    void* q = n <= HUGE_BLOCK ? take_cached(large_class(n), 16, &got, &purged) : NULL;
    if (q) {
        unlock(&large_lock);
        if (purged) recommit(q, got);
        /* Copied before the cache links the block in through its first bytes. */
        memcpy(q, p, keep < old ? keep : old);
        cx_u64 now = now_ms();
        lock(&large_lock);
        void* gone = keep_block(p, have, now);
        if (got - want >= ROOM_MIN) roomy_note(q, want, now);
        unlock(&large_lock);
        if (gone) os_free(gone, have);
        purge_cache(now);
        return q;
    }
    /* The old address leaves the table before the system can give it out again. */
    span_drop(p);
    unlock(&large_lock);
#ifdef _WIN32
    if (!grow_in_place((cx_u8*)p, have, want)) {
        /* Reserving costs addresses, not memory, so the room is free until it's committed. */
        q = want <= ((cx_usize)1 << 40) ? VirtualAlloc(NULL, want * 8, MEM_RESERVE, PAGE_READWRITE) : NULL;
        if (q && !VirtualAlloc(q, want, MEM_COMMIT, PAGE_READWRITE)) {
            VirtualFree(q, 0, MEM_RELEASE);
            q = NULL;
        }
        if (!q) q = os_alloc(want);
        memcpy(q, p, keep < old ? keep : old);
        os_free(p, have);
    } else {
        q = p;
    }
#elif defined(__APPLE__)
    /* macOS has no mremap: the block grows where it is when the addresses after it are free, which
     * a hint gives without taking what's there, and is copied when they aren't. */
    cx_u8* end = (cx_u8*)p + have;
    void* more = mmap(end, want - have, PROT_READ | PROT_WRITE, MAP_PRIVATE | MAP_ANONYMOUS, -1, 0);
    if (more == (void*)end) {
        q = p;
    } else {
        if (more != MAP_FAILED) munmap(more, want - have);
        q = os_alloc(want);
        memcpy(q, p, keep < old ? keep : old);
        os_free(p, have);
    }
#else
    /* mremap moves only a range that's one mapping, and a block isn't once part of it has other
     * flags, as std.xz's tables have for 2 MiB pages; then it's copied. */
    q = mremap(p, have, want, MREMAP_MAYMOVE);
    if (q == MAP_FAILED) {
        q = os_alloc(want);
        memcpy(q, p, keep < old ? keep : old);
        os_free(p, have);
    }
#endif
    lock(&large_lock);
    span_put(q, want);
    unlock(&large_lock);
    return q;
}

/* Gives back every big block the cache holds. Returns the bytes. */
static cx_usize trim_large(void) {
    cache_link* lists[LARGE_CLASSES];
    lock(&large_lock);
    for (unsigned c = 0; c < LARGE_CLASSES; c++) {
        lists[c] = large_free[c];
        __atomic_store_n(&large_free[c], NULL, __ATOMIC_RELAXED);
        for (cache_link* b = lists[c]; b; b = b->next) span_drop(b);
    }
    cx_usize bytes = cached;
    cached = 0;
    /* What blocks in use have past their size is still due. */
    cx_u64 next = (cx_u64)-1;
    for (unsigned i = 0; i < roomy_n; i++) {
        if (roomy[i].at + alloc_purge_ms < next) next = roomy[i].at + alloc_purge_ms;
    }
    __atomic_store_n(&purge_due, next, __ATOMIC_RELAXED);
    unlock(&large_lock);
    for (unsigned c = 0; c < LARGE_CLASSES; c++) {
        for (cache_link* b = lists[c]; b;) {
            cache_link* next = b->next;
            os_free(b, large_size(c));
            b = next;
        }
    }
    return bytes;
}

/* --- the interface ---------------------------------------------------------------------- */

/* A block of the program's, whether or not a plugin's call is running. */
static inline void* own_alloc(cx_usize n) {
    if (__builtin_expect(n <= SMALL_MAX, 1)) {
        unsigned c = small_class(n);
        heap* h = &tls;
        void* p = h->free[c];
        if (__builtin_expect(p != NULL, 1)) {
            h->free[c] = *(void**)p;
            h->count[c]--;
            return p;
        }
        cx_u8* b = h->bump[c];
        if (__builtin_expect(b < h->end[c], 1)) {
            h->bump[c] = b + class_size(c);
            return b;
        }
        return refill(h, c);
    }
    if (n >= TOO_BIG) cx_panic_capacity();
    return large_alloc(n);
}

void* cx_alloc(cx_usize n) {
#ifndef CX_PLUGIN
    if (__builtin_expect(__atomic_load_n(&ph_ever_used, __ATOMIC_RELAXED), 0) && __builtin_expect(cx_ph_cur != NULL, 0)) return ph_cur_alloc(n);
#else
    if (__builtin_expect(cx_ph_cur != NULL, 0)) return ph_cur_alloc(n);
#endif
    return own_alloc(n);
}

void cx_free(void* p, cx_usize n) {
    if (!p) return;
    if (ph_free_any(p, n)) return;
    if (__builtin_expect(n <= SMALL_MAX, 1)) {
        unsigned c = small_class(n);
        heap* h = &tls;
        put_free(h, c, p);
        if (__builtin_expect(h->count[c] > kept_lim[c], 0)) share(h, c);
        return;
    }
    large_release(p, n);
}

void* cx_realloc(void* p, cx_usize old, cx_usize n) { return cx_realloc_keep(p, old, n, old); }

/* Only the first `keep` bytes move to a new block: a list that reserved room it hasn't used
 * copies what it holds, not the room. */
void* cx_realloc_keep(void* p, cx_usize old, cx_usize n, cx_usize keep) {
    if (!p) return cx_alloc(n);
#ifndef CX_PLUGIN
    if (__builtin_expect(__atomic_load_n(&ph_ever_used, __ATOMIC_RELAXED), 0) && __builtin_expect(ph_owns(p), 0)) return ph_realloc(ph_of(p), p, old, n, keep);
#else
    if (__builtin_expect(ph_owns(p), 0)) return ph_realloc(ph_of(p), p, old, n, keep);
#endif
#ifdef CX_PLUGIN
    if (__builtin_expect(host_owns(p), 0)) return host_got(cx_host_realloc(p, old, n, keep));
#endif
    /* A block of the same size class already fits. */
    if (old <= SMALL_MAX && n <= SMALL_MAX) {
        if (small_class(old) == small_class(n)) return p;
    } else if (old > SMALL_MAX && n > SMALL_MAX && old <= HUGE_BLOCK && n <= HUGE_BLOCK) {
        if (large_class(old) == large_class(n)) return p;
    }
    if (old > SMALL_MAX && n > old) return large_grow(p, old, n, keep);
    void* q = own_alloc(n);
    const cx_usize most = old < n ? old : n;
    memcpy(q, p, keep < most ? keep : most);
    cx_free(p, old);
    return q;
}

cx_usize cx_alloc_live(void) { return 0; }
int cx_alloc_report(void) { return 0; }

/* The next step of the sweeps idle threads asked for, which one takes between looks at what it waits
 * for. Returns whether there's more for it to do: another idle thread that has them does the rest. */
int cx_alloc_idle_step(void) {
    static int idle_sweeps;
    if (CX_PROBED(LOCKS, __atomic_exchange_n(&idle_sweeps, 1, __ATOMIC_SEQ_CST))) return 0;
    unsigned c = 0;
    for (cx_u32 did = 0; did < SWEEP_BLOCKS; did += sweep_step(c, 0)) {
        if (__atomic_load_n(&sweep.cls, __ATOMIC_SEQ_CST)) continue;
        while (c < CLASSES && !__atomic_load_n(&sweep_due[c], __ATOMIC_SEQ_CST)) c++;
        if (c == CLASSES) break;
    }
    __atomic_store_n(&idle_sweeps, 0, __ATOMIC_SEQ_CST);
    /* After it lets others have them, so one that left its own here is seen. */
    if (__atomic_load_n(&sweep.cls, __ATOMIC_SEQ_CST)) return 1;
    for (c = 0; c < CLASSES; c++) {
        if (__atomic_load_n(&sweep_due[c], __ATOMIC_SEQ_CST)) return 1;
    }
    return 0;
}

/* This thread has waited a while on a queue, with nothing to do: it cuts no more from its pages
 * and shares its free blocks, as it would if it ended, so a trim can give back the pages they
 * held up, and then asks for a sweep of each class that may have some, and takes the first step. A
 * busy thread keeps them, so it takes and frees without a lock; an idle one's would only sit there
 * (CLX-117). Other threads may be busy, so it gives back whole pages, and leaves the free blocks of
 * pages in use for them. */
void cx_alloc_idle(void) {
    heap* h = &tls;
    for (unsigned c = 0; c < CLASSES; c++) {
        int sealed = h->cutting[c];
        seal(h, c);
        h->bump[c] = h->end[c] = NULL;
        if (h->free[c]) share(h, c);
        /* A trim that has the class looks at it again, for the page sealed here. */
        __atomic_store_n(&trim_again[c], 1, __ATOMIC_SEQ_CST);
        if (!__atomic_load_n(&shared[c].count, __ATOMIC_SEQ_CST)) continue;
        if (sealed || __atomic_load_n(&shared[c].put, __ATOMIC_RELAXED) != __atomic_load_n(&swept[c], __ATOMIC_RELAXED))
            __atomic_store_n(&sweep_due[c], 1, __ATOMIC_SEQ_CST);
    }
    flush_tls_large(h);
    (void)trim_large();
    (void)cx_alloc_idle_step();
}

/* `std.memory.trim`: a program gone quiet gives the system back all it can. This thread's free
 * blocks are shared first, then each small class's whole free pages go, with the free system pages
 * of those still in use (CLX-119), and the big blocks the cache keeps. Free blocks other threads
 * keep for themselves, at most 64 KiB of each size each, stay. Returns the bytes given back. */
cx_usize cx_alloc_trim(void) {
    heap* h = &tls;
    for (unsigned c = 0; c < CLASSES; c++) {
        if (h->free[c]) share(h, c);
    }
    flush_tls_large(h);
    cx_usize bytes = 0;
    for (unsigned c = 0; c < CLASSES; c++) bytes += trim_class(c);
    return bytes + trim_large();
}

/* For the allocator's tests (CLX-606). `what` 0: 1, as this allocator trims. 1: watches the class
 * of blocks of `n` bytes, counting its trims' passes from 0, or none where `n` is 0. 2: has its
 * trims wait with its lists taken out and walked where `n` is 1, and lets them go on where it's 0.
 * 3: whether one waits. 4: how many passes its trims made. 5: the `n`th of its trims' scratch
 * allocations from now fails. 6: whether CALX_ALLOC_LOW_MEM is on, as freeing a small block reads
 * it. A build on malloc gives 0 for all. */
cx_usize cx_alloc_trim_test(int what, cx_usize n) {
    switch (what) {
    case 0: return 1;
    case 1:
        if (n > SMALL_MAX) return 0;
        __atomic_store_n(&watch_passes, 0, __ATOMIC_RELEASE);
        __atomic_store_n(&watch_class, n ? (int)small_class(n) : -1, __ATOMIC_RELEASE);
        return 1;
    case 2: __atomic_store_n(&watch_hold, n ? 1 : 0, __ATOMIC_RELEASE); return 1;
    case 3: return (cx_usize)__atomic_load_n(&watch_waiting, __ATOMIC_ACQUIRE);
    case 4: return (cx_usize)__atomic_load_n(&watch_passes, __ATOMIC_ACQUIRE);
    case 5: __atomic_store_n(&watch_fail_in, (int)n, __ATOMIC_RELEASE); return 1;
    case 6: return (cx_usize)__atomic_load_n(&alloc_low_mem, __ATOMIC_RELAXED);
    default: return 0;
    }
}

#endif

#ifdef CX_PROBE
#undef cx_alloc
#undef cx_realloc
#undef cx_realloc_keep
#undef cx_free

void* cx_alloc(cx_usize n) {
    CX_PROBE_ALLOC(n);
    return probed_alloc(n);
}
void* cx_realloc(void* p, cx_usize old, cx_usize n) {
    CX_PROBE_ALLOC(n);
    return probed_realloc(p, old, n);
}
void* cx_realloc_keep(void* p, cx_usize old, cx_usize n, cx_usize keep) {
    CX_PROBE_ALLOC(n);
    return probed_realloc_keep(p, old, n, keep);
}
void cx_free(void* p, cx_usize n) {
    if (p) cx_probe_counts[CX_PROBE_FREES]++;
    probed_free(p, n);
}
#endif
