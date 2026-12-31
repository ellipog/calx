/* Freestanding wasm32 runtime for Calx (CLX-7).
 *
 * Linked instead of calx_rt.c, calx_alloc.c and calx_trace.c when targeting `wasm32`.
 * Uses zero libc headers or OS syscalls: memory comes from WebAssembly linear memory via
 * `memory.grow`, formatting writes into `String` or an optional host write hook, and panics
 * report message + location to an optional host panic hook before executing `unreachable`. */
#include "calx_rt.h"

extern cx_u8 __heap_base;

/* --- weak host hooks (overridden when user code declares calx_panic / calx_write / calx_random) --- */

__attribute__((weak)) void cx_wasm_panic_hook(const cx_u8* msg, cx_usize msg_len, const cx_u8* loc, cx_usize loc_len) {
    (void)msg;
    (void)msg_len;
    (void)loc;
    (void)loc_len;
}

__attribute__((weak)) void cx_wasm_write_hook(cx_u32 stream, const cx_u8* ptr, cx_usize len) {
    (void)stream;
    (void)ptr;
    (void)len;
}

__attribute__((weak)) void cx_wasm_random_hook(cx_u8* ptr, cx_usize len) {
    (void)ptr;
    (void)len;
    cx_panic_text("<wasm32>", "std.random.Random.system() requires a host `calx_random` import on wasm32");
}

/* --- freestanding C memory & string primitives --------------------------------------------- */

void* memcpy(void* dst, const void* src, cx_usize n) {
    cx_u8* d = (cx_u8*)dst;
    const cx_u8* s = (const cx_u8*)src;
    while (n--) *d++ = *s++;
    return dst;
}

void* memmove(void* dst, const void* src, cx_usize n) {
    cx_u8* d = (cx_u8*)dst;
    const cx_u8* s = (const cx_u8*)src;
    if (d == s || n == 0) return dst;
    if (d < s) {
        while (n--) *d++ = *s++;
    } else {
        d += n;
        s += n;
        while (n--) *--d = *--s;
    }
    return dst;
}

void* memset(void* dst, int c, cx_usize n) {
    cx_u8* d = (cx_u8*)dst;
    cx_u8 b = (cx_u8)c;
    while (n--) *d++ = b;
    return dst;
}

int memcmp(const void* a, const void* b, cx_usize n) {
    const cx_u8* x = (const cx_u8*)a;
    const cx_u8* y = (const cx_u8*)b;
    for (cx_usize i = 0; i < n; i++) {
        if (x[i] != y[i]) return (int)x[i] - (int)y[i];
    }
    return 0;
}

void* memchr(const void* s, int c, cx_usize n) {
    const cx_u8* p = (const cx_u8*)s;
    cx_u8 b = (cx_u8)c;
    for (cx_usize i = 0; i < n; i++) {
        if (p[i] == b) return (void*)(p + i);
    }
    return NULL;
}

cx_usize strlen(const char* s) {
    cx_usize n = 0;
    while (s[n]) n++;
    return n;
}

/* --- 128-bit integer compiler-rt helpers for wasm32 ---------------------------------------- */

typedef unsigned __int128 cx_u128;
typedef __int128 cx_i128;

typedef union {
    cx_u128 u;
    cx_i128 s;
    struct {
        cx_u64 lo;
        cx_u64 hi;
    } p;
} cx_w128;

cx_u128 __multi3(cx_u128 a, cx_u128 b) {
    cx_w128 x = {.u = a}, y = {.u = b};
    cx_u64 a0 = x.p.lo & 0xFFFFFFFFull, a1 = x.p.lo >> 32;
    cx_u64 b0 = y.p.lo & 0xFFFFFFFFull, b1 = y.p.lo >> 32;
    cx_u64 p00 = a0 * b0;
    cx_u64 p01 = a0 * b1;
    cx_u64 p10 = a1 * b0;
    cx_u64 p11 = a1 * b1;
    cx_u64 mid = (p00 >> 32) + (p01 & 0xFFFFFFFFull) + (p10 & 0xFFFFFFFFull);
    cx_w128 r;
    r.p.lo = (p00 & 0xFFFFFFFFull) | (mid << 32);
    r.p.hi = p11 + (p01 >> 32) + (p10 >> 32) + (mid >> 32) + x.p.lo * y.p.hi + x.p.hi * y.p.lo;
    return r.u;
}

cx_u128 __ashlti3(cx_u128 a, int b) {
    cx_w128 x = {.u = a}, r;
    unsigned s = (unsigned)b & 127u;
    if (s == 0) return a;
    if (s >= 64) {
        r.p.lo = 0;
        r.p.hi = x.p.lo << (s - 64);
    } else {
        r.p.lo = x.p.lo << s;
        r.p.hi = (x.p.hi << s) | (x.p.lo >> (64 - s));
    }
    return r.u;
}

cx_u128 __lshrti3(cx_u128 a, int b) {
    cx_w128 x = {.u = a}, r;
    unsigned s = (unsigned)b & 127u;
    if (s == 0) return a;
    if (s >= 64) {
        r.p.hi = 0;
        r.p.lo = x.p.hi >> (s - 64);
    } else {
        r.p.hi = x.p.hi >> s;
        r.p.lo = (x.p.lo >> s) | (x.p.hi << (64 - s));
    }
    return r.u;
}

cx_i128 __ashrti3(cx_i128 a, int b) {
    cx_w128 x = {.s = a}, r;
    unsigned s = (unsigned)b & 127u;
    if (s == 0) return a;
    if (s >= 64) {
        r.p.hi = (cx_u64)((cx_i64)x.p.hi >> 63);
        r.p.lo = (cx_u64)((cx_i64)x.p.hi >> (s - 64));
    } else {
        r.p.hi = (cx_u64)((cx_i64)x.p.hi >> s);
        r.p.lo = (x.p.lo >> s) | (x.p.hi << (64 - s));
    }
    return r.s;
}

/* --- exact IEEE-754 fmod / fmodf / fma / fmaf ---------------------------------------------- */

static inline cx_u64 f64_bits(double x) {
    cx_u64 u;
    __builtin_memcpy(&u, &x, 8);
    return u;
}
static inline double bits_f64(cx_u64 u) {
    double x;
    __builtin_memcpy(&x, &u, 8);
    return x;
}
static inline cx_u32 f32_bits(float x) {
    cx_u32 u;
    __builtin_memcpy(&u, &x, 4);
    return u;
}
static inline float bits_f32(cx_u32 u) {
    float x;
    __builtin_memcpy(&x, &u, 4);
    return x;
}

double fmod(double x, double y) {
    cx_u64 ux = f64_bits(x), uy = f64_bits(y);
    cx_u64 sx = ux & ((cx_u64)1 << 63);
    int ex = (int)((ux >> 52) & 0x7FFu);
    int ey = (int)((uy >> 52) & 0x7FFu);
    cx_u64 uxi = ux & ~((cx_u64)1 << 63);
    cx_u64 uyi = uy & ~((cx_u64)1 << 63);

    if (uyi == 0 || ex == 0x7FF || (ey == 0x7FF && (uyi & 0xFFFFFFFFFFFFFull) != 0)) {
        return (x * y) / (x * y);
    }
    if (uxi <= uyi) {
        return uxi == uyi ? bits_f64(sx) : x;
    }

    cx_u64 mx = uxi & 0xFFFFFFFFFFFFFull;
    cx_u64 my = uyi & 0xFFFFFFFFFFFFFull;
    if (ex == 0) {
        int s = __builtin_clzll(mx) - 11;
        mx <<= s;
        ex = 1 - s;
    } else {
        mx |= (cx_u64)1 << 52;
    }
    if (ey == 0) {
        int s = __builtin_clzll(my) - 11;
        my <<= s;
        ey = 1 - s;
    } else {
        my |= (cx_u64)1 << 52;
    }

    for (; ex > ey; ex--) {
        if (mx >= my) mx -= my;
        mx <<= 1;
    }
    if (mx >= my) mx -= my;
    if (mx == 0) return bits_f64(sx);

    while (mx < ((cx_u64)1 << 52)) {
        mx <<= 1;
        ex--;
    }
    if (ex > 0) {
        mx = (mx & 0xFFFFFFFFFFFFFull) | ((cx_u64)ex << 52);
    } else {
        mx >>= (1 - ex);
    }
    return bits_f64(sx | mx);
}

float fmodf(float x, float y) {
    cx_u32 ux = f32_bits(x), uy = f32_bits(y);
    cx_u32 sx = ux & 0x80000000u;
    int ex = (int)((ux >> 23) & 0xFFu);
    int ey = (int)((uy >> 23) & 0xFFu);
    cx_u32 uxi = ux & 0x7FFFFFFFu;
    cx_u32 uyi = uy & 0x7FFFFFFFu;

    if (uyi == 0 || ex == 0xFF || (ey == 0xFF && (uyi & 0x7FFFFFu) != 0)) {
        return (x * y) / (x * y);
    }
    if (uxi <= uyi) {
        return uxi == uyi ? bits_f32(sx) : x;
    }

    cx_u32 mx = uxi & 0x7FFFFFu;
    cx_u32 my = uyi & 0x7FFFFFu;
    if (ex == 0) {
        int s = __builtin_clz(mx) - 8;
        mx <<= s;
        ex = 1 - s;
    } else {
        mx |= 1u << 23;
    }
    if (ey == 0) {
        int s = __builtin_clz(my) - 8;
        my <<= s;
        ey = 1 - s;
    } else {
        my |= 1u << 23;
    }

    for (; ex > ey; ex--) {
        if (mx >= my) mx -= my;
        mx <<= 1;
    }
    if (mx >= my) mx -= my;
    if (mx == 0) return bits_f32(sx);

    while (mx < (1u << 23)) {
        mx <<= 1;
        ex--;
    }
    if (ex > 0) {
        mx = (mx & 0x7FFFFFu) | ((cx_u32)ex << 23);
    } else {
        mx >>= (1 - ex);
    }
    return bits_f32(sx | mx);
}

/* Exact IEEE-754 single-rounded fused multiply-add for f64: `a * b + c`.
 * Decomposes finite non-zero inputs into signed integer significands + exponents, computes the
 * exact 106-bit product + shifted addend with a sticky bit, and rounds once to nearest-even. */
double fma(double a, double b, double c) {
    cx_u64 ua = f64_bits(a), ub = f64_bits(b), uc = f64_bits(c);
    int ea = (int)((ua >> 52) & 0x7FFu);
    int eb = (int)((ub >> 52) & 0x7FFu);
    int ec = (int)((uc >> 52) & 0x7FFu);
    cx_u64 ma = ua & 0xFFFFFFFFFFFFFull;
    cx_u64 mb = ub & 0xFFFFFFFFFFFFFull;
    cx_u64 mc = uc & 0xFFFFFFFFFFFFFull;

    /* NaN, Inf, or zero fast paths. */
    if (ea == 0x7FF || eb == 0x7FF || ec == 0x7FF) {
        return a * b + c;
    }
    if ((ea == 0 && ma == 0) || (eb == 0 && mb == 0)) {
        return a * b + c;
    }
    if (ec == 0 && mc == 0) {
        return a * b;
    }

    int sa = (int)(ua >> 63), sb = (int)(ub >> 63), sc = (int)(uc >> 63);
    int sp = sa ^ sb;

    /* Normalize significands to 53 bits with bit 52 set; true value = m * 2^(e - 1075). */
    if (ea == 0) {
        int s = __builtin_clzll(ma) - 11;
        ma <<= s;
        ea = 1 - s;
    } else {
        ma |= (cx_u64)1 << 52;
    }
    if (eb == 0) {
        int s = __builtin_clzll(mb) - 11;
        mb <<= s;
        eb = 1 - s;
    } else {
        mb |= (cx_u64)1 << 52;
    }
    if (ec == 0) {
        int s = __builtin_clzll(mc) - 11;
        mc <<= s;
        ec = 1 - s;
    } else {
        mc |= (cx_u64)1 << 52;
    }

    /* Exact 106-bit product p = ma * mb; value = (-1)^sp * p * 2^ep. */
    cx_u128 p = (cx_u128)ma * (cx_u128)mb;
    int ep = (ea - 1075) + (eb - 1075);
    /* Normalize p so its top bit is at bit 105 (value in [2^105, 2^106)). */
    if (p < ((cx_u128)1 << 105)) {
        p <<= 1;
        ep--;
    }

    /* Shift both operands into a common 128-bit accumulator with sticky bit.
     * Place the larger operand's top bit at bit 110 (room for carry up to bit 111),
     * leaving >= 57 fractional bits below the 53-bit significand so sticky rounding is exact. */
    cx_u128 z = (cx_u128)mc << 53;
    int ez = (ec - 1075) - 53;
    /* Now p has top bit at 105 (magnitude ~ 2^(ep+105)), z has top bit at 105 (magnitude ~ 2^(ez+105)). */

    int r_sign = sp;
    int er = ep;
    cx_u128 big = p, sml = z;
    int diff = ep - ez;
    if (diff < 0 || (diff == 0 && z > p)) {
        big = z;
        sml = p;
        r_sign = sc;
        er = ez;
        diff = -diff;
    }

    /* Shift big left by 5 so top bit is at bit 110; shift sml right by (diff - 5) with sticky bit. */
    big <<= 5;
    er -= 5;
    cx_u128 sticky = 0;
    int rshift = diff - 5;
    if (rshift < 0) {
        sml <<= (-rshift);
    } else if (rshift >= 120) {
        sticky = sml != 0;
        sml = 0;
    } else if (rshift > 0) {
        cx_u128 mask = ((cx_u128)1 << rshift) - 1;
        sticky = (sml & mask) != 0;
        sml >>= rshift;
    }

    cx_u128 sum;
    if (sp == sc) {
        sum = big + sml;
    } else {
        /* Exact subtraction: if sticky != 0, we subtract a tiny bit more than sml, so borrow 1
         * from (big - sml) and keep sticky = 1 (since 1 - eps has sticky = 1). */
        sum = big - sml;
        if (sticky) {
            sum--;
        }
        if (sum == 0 && !sticky) {
            /* Exact cancellation yields +0.0 in round-to-nearest-even. */
            return 0.0;
        }
    }

    /* Find position of highest set bit in `sum`. */
    cx_w128 sw = {.u = sum};
    int msb = sw.p.hi ? (127 - __builtin_clzll(sw.p.hi)) : (63 - __builtin_clzll(sw.p.lo));
    /* Value = sum * 2^er + sticky * 2^(er - 1). Top bit represents 2^(er + msb).
     * Unbiased IEEE exponent = er + msb; biased = er + msb + 1023. */
    int exp_biased = er + msb + 1023;
    int shift = msb - 52; /* bits below bit 52 of the significand */
    if (exp_biased <= 0) {
        /* Subnormal or underflow: need extra right shift by (1 - exp_biased). */
        shift += (1 - exp_biased);
        exp_biased = 0;
    }

    cx_u64 sig;
    int round_bit = 0, st = (sticky != 0);
    if (shift <= 0) {
        sig = (cx_u64)(sum << (-shift));
    } else if (shift >= 128) {
        sig = 0;
        st = 1;
    } else {
        cx_u128 low_mask = ((cx_u128)1 << (shift - 1)) - 1;
        round_bit = (int)((sum >> (shift - 1)) & 1);
        st |= (sum & low_mask) != 0;
        sig = (cx_u64)(sum >> shift);
    }

    /* Round to nearest, ties to even. */
    if (round_bit && (st || (sig & 1))) {
        sig++;
        if (exp_biased == 0 && sig == ((cx_u64)1 << 52)) {
            exp_biased = 1;
        } else if (sig == ((cx_u64)1 << 53)) {
            sig >>= 1;
            exp_biased++;
        }
    }

    cx_u64 sign_bit = (cx_u64)r_sign << 63;
    if (exp_biased >= 0x7FF) {
        return bits_f64(sign_bit | ((cx_u64)0x7FFu << 52));
    }
    if (exp_biased == 0) {
        return bits_f64(sign_bit | sig);
    }
    return bits_f64(sign_bit | ((cx_u64)exp_biased << 52) | (sig & 0xFFFFFFFFFFFFFull));
}

float fmaf(float a, float b, float c) {
    /* `double(a) * double(b)` is exact (<= 48 bits in 53-bit significand). Compute exact Knuth
     * TwoSum (r, e) of ab + c, then round r to odd when e != 0 so the final cast to float is
     * single-rounded for every normal and subnormal f32 (Boldo & Melquiond). */
    double ab = (double)a * (double)b;
    double r = ab + (double)c;
    cx_u64 ur = f64_bits(r);
    if (((ur >> 52) & 0x7FFu) != 0x7FFu && (ur & ~((cx_u64)1 << 63)) != 0 && (ur & 1ull) == 0) {
        double v = r - ab;
        double e = (ab - (r - v)) + ((double)c - v);
        if (e != 0.0) {
            if ((e > 0.0) == (r > 0.0)) ur++;
            else ur--;
            r = bits_f64(ur);
        }
    }
    return (float)r;
}

/* --- linear-memory allocator --------------------------------------------------------------- */

#define WASM_PAGE_SIZE ((cx_usize)65536)
#define WASM_SMALL_CLASSES 12 /* 16, 32, 64, ..., 32768 */
#define WASM_MAX_SMALL ((cx_usize)32768)

typedef struct cx_wasm_free {
    struct cx_wasm_free* next;
} cx_wasm_free;

typedef struct cx_wasm_large {
    struct cx_wasm_large* next;
    cx_usize size;
} cx_wasm_large;

static cx_u8* heap_cur;
static cx_u8* heap_end;
static cx_wasm_free* small_free[WASM_SMALL_CLASSES];
static cx_wasm_large* large_free;
static cx_usize alloc_live_bytes;

static void heap_init(void) {
    cx_usize base = ((cx_usize)&__heap_base + 15u) & ~(cx_usize)15u;
    heap_cur = (cx_u8*)base;
    cx_usize pages = __builtin_wasm_memory_size(0);
    heap_end = (cx_u8*)(pages * WASM_PAGE_SIZE);
}

static void* heap_bump(cx_usize bytes) {
    if (!heap_cur) heap_init();
    cx_usize avail = (cx_usize)(heap_end - heap_cur);
    if (bytes > avail) {
        cx_usize need = bytes - avail;
        cx_usize pages = (need + WASM_PAGE_SIZE - 1u) / WASM_PAGE_SIZE;
        if (pages == 0) pages = 1;
        cx_usize prev = __builtin_wasm_memory_grow(0, pages);
        if (prev == (cx_usize)-1) cx_panic_capacity();
        heap_end = (cx_u8*)((prev + pages) * WASM_PAGE_SIZE);
    }
    void* p = heap_cur;
    heap_cur += bytes;
    return p;
}

static int small_class(cx_usize size) {
    if (size <= 16) return 0;
    return 32 - __builtin_clz((cx_u32)(size - 1u)) - 4;
}

void* cx_alloc(cx_usize size) {
    if (size == 0) size = 1;
    if (size > ((cx_usize)-1 >> 1)) cx_panic_capacity();
    if (size <= WASM_MAX_SMALL) {
        int cls = small_class(size);
        cx_usize bsize = (cx_usize)16u << cls;
        cx_wasm_free* f = small_free[cls];
        void* p;
        if (f) {
            small_free[cls] = f->next;
            p = f;
        } else {
            p = heap_bump(bsize);
        }
        alloc_live_bytes += size;
        return p;
    }
    cx_usize bsize = (size + 15u) & ~(cx_usize)15u;
    cx_wasm_large** prev = &large_free;
    for (cx_wasm_large* cur = large_free; cur; prev = &cur->next, cur = cur->next) {
        if (cur->size >= bsize) {
            cx_usize rem = cur->size - bsize;
            if (rem) {
                cx_wasm_large* tail = (cx_wasm_large*)((cx_u8*)cur + bsize);
                tail->next = cur->next;
                tail->size = rem;
                *prev = tail;
            } else {
                *prev = cur->next;
            }
            alloc_live_bytes += size;
            return cur;
        }
    }
    void* p = heap_bump(bsize);
    alloc_live_bytes += size;
    return p;
}

void cx_free(void* p, cx_usize size) {
    if (!p) return;
    if (size == 0) size = 1;
    if (alloc_live_bytes >= size) alloc_live_bytes -= size;
    else alloc_live_bytes = 0;
    if (size <= WASM_MAX_SMALL) {
        int cls = small_class(size);
        cx_wasm_free* f = (cx_wasm_free*)p;
        f->next = small_free[cls];
        small_free[cls] = f;
        return;
    }
    /* In address order, each joined with the free block before and after it. A program that frees
     * large blocks of many sizes would else keep only small pieces of them, and take more memory for
     * each large one it makes (CLX-825). */
    cx_usize bsize = (size + 15u) & ~(cx_usize)15u;
    cx_wasm_large* blk = (cx_wasm_large*)p;
    cx_wasm_large* before = NULL;
    cx_wasm_large* after = large_free;
    while (after && after < blk) {
        before = after;
        after = after->next;
    }
    blk->size = bsize;
    blk->next = after;
    if (after && (cx_u8*)blk + bsize == (cx_u8*)after) {
        blk->size += after->size;
        blk->next = after->next;
    }
    if (before && (cx_u8*)before + before->size == (cx_u8*)blk) {
        before->size += blk->size;
        before->next = blk->next;
        blk = before;
    } else if (before) {
        before->next = blk;
    } else {
        large_free = blk;
    }
    /* The last one goes back to the end, for blocks of any size. */
    if ((cx_u8*)blk + blk->size == heap_cur) {
        cx_wasm_large** at = &large_free;
        while (*at != blk) at = &(*at)->next;
        *at = NULL;
        heap_cur = (cx_u8*)blk;
    }
}

void* cx_realloc_keep(void* p, cx_usize old, cx_usize size, cx_usize keep) {
    if (!p) return cx_alloc(size);
    if (size == 0) {
        cx_free(p, old);
        return NULL;
    }
    cx_usize old_n = old ? old : 1;
    if (old_n <= WASM_MAX_SMALL && size <= WASM_MAX_SMALL && small_class(old_n) == small_class(size)) {
        if (alloc_live_bytes >= old_n) alloc_live_bytes -= old_n;
        else alloc_live_bytes = 0;
        alloc_live_bytes += size;
        return p;
    }
    void* q = cx_alloc(size);
    cx_usize n = keep < size ? keep : size;
    if (n) memcpy(q, p, n);
    cx_free(p, old);
    return q;
}

void* cx_realloc(void* p, cx_usize old, cx_usize size) { return cx_realloc_keep(p, old, size, old); }

cx_usize cx_alloc_live(void) { return alloc_live_bytes; }

cx_usize cx_alloc_trim(void) { return 0; }

/* --- output, formatting, and panics -------------------------------------------------------- */

static cx_String* fmt_to;
static int to_stderr;
static int in_panic;
static cx_u8 panic_buf[4096];
static cx_usize panic_len;
static const char* panic_loc;
static int exit_code_val;

_Thread_local int cx_crit_depth;

static cx_usize utf8_put(cx_u8* b, cx_rune c) {
    if (c < 0x80) {
        b[0] = (cx_u8)c;
        return 1;
    }
    if (c < 0x800) {
        b[0] = (cx_u8)(0xC0 | (c >> 6));
        b[1] = (cx_u8)(0x80 | (c & 0x3F));
        return 2;
    }
    if (c < 0x10000) {
        b[0] = (cx_u8)(0xE0 | (c >> 12));
        b[1] = (cx_u8)(0x80 | ((c >> 6) & 0x3F));
        b[2] = (cx_u8)(0x80 | (c & 0x3F));
        return 3;
    }
    b[0] = (cx_u8)(0xF0 | (c >> 18));
    b[1] = (cx_u8)(0x80 | ((c >> 12) & 0x3F));
    b[2] = (cx_u8)(0x80 | ((c >> 6) & 0x3F));
    b[3] = (cx_u8)(0x80 | (c & 0x3F));
    return 4;
}

static void write_bytes(const void* p, cx_usize n) {
    if (n == 0) return;
    if (fmt_to) {
        cx_string_push_bytes(fmt_to, (const cx_u8*)p, n);
        return;
    }
    if (in_panic) {
        cx_usize room = sizeof(panic_buf) - panic_len;
        cx_usize take = n < room ? n : room;
        if (take) {
            memcpy(panic_buf + panic_len, p, take);
            panic_len += take;
        }
        return;
    }
    cx_wasm_write_hook(to_stderr ? 2u : 1u, (const cx_u8*)p, n);
}

static void write_cstr(const char* s) { write_bytes(s, strlen(s)); }

void cx_start(int argc, char** argv) {
    (void)argc;
    (void)argv;
    exit_code_val = 0;
}

int cx_finish(void) { return exit_code_val; }

void cx_exit_status(int code) { exit_code_val = code; }

void cx_export_enter(const char* name) { (void)name; }

void cx_foreign_threads(void) {}

cx_String* cx_fmt_begin(cx_String* s) {
    cx_String* prev = fmt_to;
    fmt_to = s;
    return prev;
}

void cx_fmt_end(cx_String* previous) { fmt_to = previous; }

cx_out_to cx_err_begin(void) {
    cx_out_to was = {fmt_to, to_stderr};
    fmt_to = NULL;
    to_stderr = 1;
    return was;
}

void cx_err_end(cx_out_to was) {
    fmt_to = (cx_String*)was.fmt;
    to_stderr = was.err;
}

void cx_print_str(cx_str s) { write_bytes(s.ptr, s.len); }

void cx_print_u64(cx_u64 v) {
    char buf[32];
    int n = cx_u64_text(v, buf + sizeof buf);
    write_bytes(buf + sizeof buf - n, (cx_usize)n);
}

void cx_print_i64(cx_i64 v) {
    char buf[32];
    cx_u64 u = v < 0 ? (cx_u64)0 - (cx_u64)v : (cx_u64)v;
    int n = cx_u64_text(u, buf + sizeof buf);
    char* p = buf + sizeof buf - n;
    if (v < 0) {
        *--p = '-';
        n++;
    }
    write_bytes(p, (cx_usize)n);
}

void cx_print_bool(cx_bool v) {
    if (v) write_bytes("true", 4);
    else write_bytes("false", 5);
}

void cx_print_rune(cx_rune c) {
    cx_u8 b[4];
    write_bytes(b, utf8_put(b, c));
}

void cx_print_char(cx_char c) { cx_print_rune(c >= 0xD800 && c <= 0xDFFF ? 0xFFFD : c); }

void cx_print_newline(void) { write_bytes("\n", 1); }

void cx_print_handle(cx_handle h) {
    write_cstr("Handle(");
    cx_print_u64(h.index);
    write_cstr(", ");
    cx_print_u64(h.gen);
    write_cstr(")");
}

cx_usize cx_in_read(cx_u8* p, cx_usize n) {
    (void)p;
    (void)n;
    return 0;
}

void cx_out_write(const cx_u8* p, cx_usize n) { cx_wasm_write_hook(1u, p, n); }

void cx_out_flush(void) {}

cx_i32 cx_out_flush_checked(void) { return 0; }

cx_u32 cx_out_gone(void) { return 0; }

cx_u32 cx_out_is_terminal(void) { return 0; }

/* --- panic handling ------------------------------------------------------------------------ */

void cx_panic_begin(const char* at) {
    fmt_to = NULL;
    to_stderr = 1;
    in_panic = 1;
    panic_len = 0;
    panic_loc = at ? at : "<unknown>";
}

CX_COLD void cx_panic_end(void) {
    const char* loc = panic_loc ? panic_loc : "<unknown>";
    cx_usize loc_len = strlen(loc);
    in_panic = 0;
    cx_wasm_panic_hook(panic_buf, panic_len, (const cx_u8*)loc, loc_len);
    __builtin_trap();
}

CX_COLD void cx_panic_text(const char* at, const char* message) {
    cx_panic_begin(at);
    write_cstr(message);
    cx_panic_end();
}

CX_COLD void cx_panic_index(cx_usize index, cx_usize length, const char* at) {
    cx_panic_begin(at);
    write_cstr("index ");
    cx_print_u64(index);
    write_cstr(" out of bounds for length ");
    cx_print_u64(length);
    cx_panic_end();
}

CX_COLD void cx_panic_div_zero(const char* at) { cx_panic_text(at, "division by zero"); }

CX_COLD void cx_panic_unwrap(const char* at) { cx_panic_text(at, "unwrapped `none`"); }

CX_COLD void cx_panic_unwrap_err(const char* at) { cx_panic_text(at, "unwrapped an error"); }

CX_COLD void cx_panic_insert(cx_usize index, cx_usize length, const char* at) {
    cx_panic_begin(at);
    write_cstr("insert index ");
    cx_print_u64(index);
    write_cstr(" out of bounds for length ");
    cx_print_u64(length);
    cx_panic_end();
}

CX_COLD void cx_panic_set_len(cx_usize length, cx_usize capacity, const char* at) {
    cx_panic_begin(at);
    write_cstr("set_len ");
    cx_print_u64(length);
    write_cstr(" exceeds capacity ");
    cx_print_u64(capacity);
    cx_panic_end();
}

CX_COLD void cx_panic_capacity(void) { cx_panic_text("<memory>", "out of memory"); }

CX_COLD void cx_panic_capacity_held(void) { cx_panic_text("<memory>", "out of memory"); }

CX_COLD void cx_panic_order(const char* at) { cx_panic_text(at, "unordered float comparison"); }

CX_COLD void cx_panic_truncate(cx_usize n, cx_usize length, const char* at) {
    cx_panic_begin(at);
    write_cstr("truncate index ");
    cx_print_u64(n);
    write_cstr(" is not a UTF-8 boundary in length ");
    cx_print_u64(length);
    cx_panic_end();
}

CX_COLD void cx_panic_slice(cx_str s, cx_usize lo, cx_usize hi, cx_bool inclusive, const char* at) {
    cx_panic_begin(at);
    write_cstr("slice ");
    cx_print_u64(lo);
    write_cstr(inclusive ? "..=" : "..");
    cx_print_u64(hi);
    write_cstr(" out of bounds for string of length ");
    cx_print_u64(s.len);
    cx_panic_end();
}

CX_COLD void cx_panic_elements(cx_usize lo, cx_usize hi, cx_bool inclusive, cx_usize length, const char* at) {
    cx_panic_begin(at);
    write_cstr("slice ");
    cx_print_u64(lo);
    write_cstr(inclusive ? "..=" : "..");
    cx_print_u64(hi);
    write_cstr(" out of bounds for length ");
    cx_print_u64(length);
    cx_panic_end();
}

CX_COLD void cx_panic_key(const char* at) { cx_panic_text(at, "key not found in map"); }

CX_COLD void cx_panic_handle(cx_handle h, const char* at) {
    cx_panic_begin(at);
    write_cstr("stale handle ");
    cx_print_handle(h);
    cx_panic_end();
}

CX_COLD void cx_panic_range(const char* at) { cx_panic_text(at, "range start is after end"); }

CX_COLD void cx_panic_marks(cx_usize marks, cx_usize length, const char* at) {
    cx_panic_begin(at);
    write_cstr("remove_marked got ");
    cx_print_u64(marks);
    write_cstr(" marks for length ");
    cx_print_u64(length);
    cx_panic_end();
}

CX_COLD void cx_panic_key_marks(cx_usize marks, cx_usize keys, const char* at) {
    cx_panic_begin(at);
    write_cstr("remove_marked got ");
    cx_print_u64(marks);
    write_cstr(" marks for ");
    cx_print_u64(keys);
    write_cstr(" keys");
    cx_panic_end();
}

CX_COLD void cx_panic_load_factor(const char* at) { cx_panic_text(at, "load factor must be between 0 and 1"); }

CX_COLD void cx_panic_table_size(const char* at) { cx_panic_text(at, "table size out of range"); }

CX_COLD void cx_panic_radix(cx_u32 radix, const char* at) {
    cx_panic_begin(at);
    write_cstr("a radix is from 2 to 36, not ");
    cx_print_u64(radix);
    cx_panic_end();
}

cx_bool cx_isolate(void (*run)(void*), void* arg) {
    run(arg);
    return 1;
}

const cx_u8* cx_panic_caught(cx_u32 part) {
    (void)part;
    return (const cx_u8*)"";
}

cx_usize cx_panic_caught_len(cx_u32 part) {
    (void)part;
    return 0;
}

cx_u64 cx_panic_caught_trace(void) { return 0; }
void cx_panic_caught_done(void) {}
const cx_String* cx_panic_trace_read(const cx_String* trace, cx_u64 raw) { (void)raw; return trace; }
cx_String* cx_panic_trace_mut(cx_String* trace, cx_u64* raw) { (void)raw; return trace; }
cx_u64 cx_panic_trace_retain(cx_u64 raw) { (void)raw; return 0; }
void cx_panic_trace_release(cx_u64 raw) { (void)raw; }
cx_u64 cx_trace_symbolize_count(void) { return 0; }

void cx_panic_push(const cx_u8* text, cx_usize len, cx_u32 values, cx_i64 a, cx_i64 b, cx_i64 c, cx_i64 d) {
    (void)text;
    (void)len;
    (void)values;
    (void)a;
    (void)b;
    (void)c;
    (void)d;
}

cx_bool cx_panic_pop(void) { return 0; }
cx_usize cx_panic_context_count(cx_u32 src) { (void)src; return 0; }
cx_usize cx_panic_context_more(cx_u32 src) { (void)src; return 0; }
const cx_u8* cx_panic_context_text(cx_u32 src, cx_usize i) { (void)src; (void)i; return (const cx_u8*)""; }
cx_usize cx_panic_context_text_len(cx_u32 src, cx_usize i) { (void)src; (void)i; return 0; }

/* --- growing lists & deques ---------------------------------------------------------------- */

static void* grow_keeping(void* ptr, cx_usize* cap, cx_usize len, cx_usize extra, cx_usize size, int whole) {
    cx_usize max = ((cx_usize)-1 / 2) / (size ? size : 1);
    if (len > max || extra > max - len) cx_panic_capacity();
    cx_usize need = len + extra, old = *cap;
    if (need <= old) return ptr;
    cx_usize n = old <= max / 2 ? old * 2 : max;
    if (n < need) n = need;
    cx_usize min_cap = size > 0 && size < 4 ? (16 / size) : 4;
    if (n < min_cap && max >= min_cap) n = min_cap;
    *cap = n;
    return cx_realloc_keep(ptr, old * size, n * size, (whole ? old : len) * size);
}

__attribute__((noinline)) void* cx_grow_to(void* ptr, cx_usize* cap, cx_usize len, cx_usize extra, cx_usize size) {
    return grow_keeping(ptr, cap, len, extra, size, 0);
}

__attribute__((noinline)) void* cx_deque_grow_to(void* ptr, cx_usize* head, cx_usize* cap, cx_usize len, cx_usize extra,
                                                 cx_usize size) {
    cx_usize old = *cap;
    ptr = grow_keeping(ptr, cap, len, extra, size, 1);
    cx_usize n = *cap;
    if (n == old || *head + len <= old) return ptr;
    cx_usize a = old - *head, b = len - a;
    char* p = (char*)ptr;
    if (b <= a && b <= n - old) {
        memcpy(p + old * size, p, b * size);
    } else {
        memmove(p + (n - a) * size, p + *head * size, a * size);
        *head = n - a;
    }
    return ptr;
}

/* --- arenas -------------------------------------------------------------------------------- */

#define CX_ARENA_FIRST ((cx_usize)8192)

cx_Arena cx_arena_new(cx_usize first) {
    cx_Arena a;
    a.s = (cx_arena_state*)cx_alloc(sizeof(cx_arena_state));
    memset(a.s, 0, sizeof(cx_arena_state));
    if (first > (cx_usize)-1 / 4) cx_panic_capacity();
    a.s->first = (first ? first : CX_ARENA_FIRST) + sizeof(cx_arena_chunk);
    return a;
}

static cx_u8* cx_arena_data(cx_arena_chunk* c) { return (cx_u8*)(c + 1); }

static void cx_arena_free_chunks(cx_arena_chunk* c) {
    while (c) {
        cx_arena_chunk* prev = c->prev;
        cx_free(c, c->size);
        c = prev;
    }
}

static void cx_arena_start(cx_arena_state* s, cx_arena_chunk* c) {
    s->chunk = c;
    s->top = cx_arena_data(c);
    s->end = (cx_u8*)c + c->size;
}

void cx_drop_Arena(cx_Arena* a) {
    if (!a->s) return;
    cx_arena_free_chunks(a->s->chunk);
    cx_free(a->s, sizeof(cx_arena_state));
}

cx_Arena cx_copy_Arena(const cx_Arena* a) { return cx_arena_new(a->s->first - sizeof(cx_arena_chunk)); }

void cx_arena_reset(cx_Arena* a) {
    cx_arena_state* s = a->s;
    cx_arena_chunk* c = s->chunk;
    if (!c) return;
    if (c->prev) {
        cx_usize total = 0;
        for (cx_arena_chunk* x = c; x; x = x->prev) total += x->size;
        cx_arena_free_chunks(c);
        c = (cx_arena_chunk*)cx_alloc(total);
        c->prev = NULL;
        c->size = total;
    }
    cx_arena_start(s, c);
    s->full = 0;
}

cx_usize cx_arena_used(const cx_Arena* a) {
    const cx_arena_state* s = a->s;
    return s->chunk ? s->full + (cx_usize)(s->top - cx_arena_data(s->chunk)) : 0;
}

void* cx_arena_more(cx_arena_state* s, void* ptr, cx_usize len, cx_usize bytes, cx_usize size, cx_usize align) {
    cx_usize want = s->chunk ? s->chunk->size * 2 : s->first;
    if (bytes > (cx_usize)-1 / 4) cx_panic_capacity();
    cx_usize need = sizeof(cx_arena_chunk) + bytes + align;
    if (want < need) want = need;
    cx_arena_chunk* c = (cx_arena_chunk*)cx_alloc(want);
    c->prev = s->chunk;
    c->size = want;
    if (s->chunk) s->full += (cx_usize)(s->top - cx_arena_data(s->chunk));
    cx_arena_start(s, c);
    cx_usize pad = (cx_usize)(-(__UINTPTR_TYPE__)s->top & (align - 1));
    cx_u8* q = s->top + pad;
    s->top = q + bytes;
    if (len) memcpy(q, ptr, len * size);
    return q;
}

/* --- strings, UTF-8, and search ------------------------------------------------------------ */

__attribute__((noinline)) cx_u8* cx_string_grow_to(cx_u8* ptr, cx_usize* cap, cx_usize len, cx_usize extra) {
    if (extra > (cx_usize)-1 / 2 - len) cx_panic_capacity();
    cx_usize need = len + extra, old = *cap;
    if ((cx_isize)old <= 0) {
        if (need == 0) return ptr;
        cx_usize n = need < 16 ? 16 : need;
        cx_u8* p = (cx_u8*)cx_alloc(n);
        if (len) memcpy(p, ptr, len);
        *cap = n;
        return p;
    }
    if (need <= old) return ptr;
    cx_usize n = old * 2;
    if (n < need) n = need;
    *cap = n;
    return (cx_u8*)cx_realloc_keep(ptr, old, n, len);
}

void cx_string_reserve(cx_String* s, cx_usize extra) {
    cx_usize cap = s->cap;
    s->ptr = cx_string_grow_to(s->ptr, &cap, s->len, extra);
    s->cap = cap;
}

__attribute__((noinline)) cx_u8* cx_string_push_rune_to(cx_u8* ptr, cx_usize* cap, cx_usize* len, cx_rune c) {
    cx_u8 b[4];
    cx_usize n = utf8_put(b, c), at = *len;
    if ((cx_isize)*cap <= 0 || at + n > *cap) ptr = cx_string_grow_to(ptr, cap, at, n);
    memcpy(ptr + at, b, n);
    *len = at + n;
    return ptr;
}

cx_String cx_copy_String(const cx_String* s) {
    if (s->cap == 0) return *s;
    cx_String r = {0, 0, 0};
    if (s->len == 0) return r;
    r.ptr = (cx_u8*)cx_alloc(s->len);
    memcpy(r.ptr, s->ptr, s->len);
    r.len = r.cap = s->len;
    return r;
}

cx_String cx_string_from(cx_str s) {
    cx_String r = {0, 0, 0};
    cx_string_push_bytes(&r, s.ptr, s.len);
    return r;
}

cx_skey cx_skey_long(cx_String s) {
    cx_skey k;
    if ((cx_isize)s.cap > 0) {
        k.h.ptr = s.cap == s.len ? s.ptr : (cx_u8*)cx_realloc(s.ptr, s.cap, s.len);
    } else {
        k.h.ptr = (cx_u8*)cx_alloc(s.len);
        memcpy(k.h.ptr, s.ptr, s.len);
    }
#if __SIZEOF_POINTER__ == 4
    k.h._pad = 0;
#endif
    k.h.len = (cx_u64)s.len;
    return k;
}

cx_String cx_string_interned(cx_str s) { return cx_string_from(s); }

cx_usize cx_bytes_below(const cx_u8* p, cx_usize n, cx_u8 limit) {
    cx_usize i = 0;
    while (i < n && p[i] < limit) i++;
    return i;
}

cx_bool cx_utf8_valid(const cx_u8* p, cx_usize n) {
    cx_usize i = 0;
    while (i < n) {
        cx_u8 c = p[i];
        if (c < 0x80) {
            i++;
            continue;
        }
        cx_usize len;
        cx_u32 cp, min;
        if (c >= 0xC2 && c <= 0xDF) {
            len = 2, cp = c & 0x1F, min = 0x80;
        } else if ((c & 0xF0) == 0xE0) {
            len = 3, cp = c & 0x0F, min = 0x800;
        } else if (c >= 0xF0 && c <= 0xF4) {
            len = 4, cp = c & 0x07, min = 0x10000;
        } else {
            return 0;
        }
        if (n - i < len) return 0;
        for (cx_usize k = 1; k < len; k++) {
            if ((p[i + k] & 0xC0) != 0x80) return 0;
            cp = cp << 6 | (p[i + k] & 0x3F);
        }
        if (cp < min || cp > 0x10FFFF || (cp >= 0xD800 && cp <= 0xDFFF)) return 0;
        i += len;
    }
    return 1;
}

cx_i32 cx_str_java_hash(cx_str s) {
    const cx_u8* p = s.ptr;
    cx_usize n = s.len, i = 0;
    cx_u32 h = 0;
    while (i < n) {
        if (p[i] < 0x80) {
            h = h * 31u + p[i++];
            continue;
        }
        cx_rune r = cx_utf8_next(p, &i);
        if (r < 0x10000) {
            h = h * 31u + r;
        } else {
            r -= 0x10000;
            h = h * 31u + (0xD800u | (r >> 10));
            h = h * 31u + (0xDC00u | (r & 0x3FFu));
        }
    }
    return (cx_i32)h;
}

cx_usize cx_str_utf16_len(cx_str s) {
    cx_usize n = 0;
    for (cx_usize i = 0; i < s.len; i++) {
        cx_u8 b = s.ptr[i];
        n += (b & 0xC0) != 0x80;
        n += b >= 0xF0;
    }
    return n;
}

/* --- integer parsing ----------------------------------------------------------------------- */

static cx_bool parse_digits(const cx_u8* p, cx_usize n, cx_u64 limit, cx_u64* out) {
    if (n == 0) return 0;
    cx_u64 v = 0;
    for (cx_usize i = 0; i < n; i++) {
        unsigned d = (unsigned)p[i] - '0';
        if (d > 9) return 0;
        if (d > limit || v > (limit - d) / 10) return 0;
        v = v * 10 + d;
    }
    *out = v;
    return 1;
}

cx_bool cx_parse_i64(cx_str s, cx_i64 lo, cx_i64 hi, cx_i64* out) {
    *out = 0;
    if (s.len == 0) return 0;
    int neg = s.ptr[0] == '-';
    cx_usize skip = neg || s.ptr[0] == '+';
    cx_u64 v;
    if (!parse_digits(s.ptr + skip, s.len - skip, neg ? (cx_u64)0 - (cx_u64)lo : (cx_u64)hi, &v)) return 0;
    *out = neg ? (cx_i64)((cx_u64)0 - v) : (cx_i64)v;
    return 1;
}

cx_bool cx_parse_u64(cx_str s, cx_u64 hi, cx_u64* out) {
    *out = 0;
    if (s.len == 0 || s.ptr[0] == '-') return 0;
    cx_usize skip = s.ptr[0] == '+';
    return parse_digits(s.ptr + skip, s.len - skip, hi, out);
}

static cx_bool parse_radix_digits(const cx_u8* p, cx_usize n, cx_u32 radix, cx_u64 limit, cx_u64* out) {
    if (n == 0) return 0;
    cx_u64 v = 0;
    for (cx_usize i = 0; i < n; i++) {
        unsigned b = p[i], d = b - '0';
        if (d > 9) d = (b | 0x20) - 'a' < 26 ? (b | 0x20) - 'a' + 10 : 99;
        if (d >= radix) return 0;
        if (d > limit || v > (limit - d) / radix) return 0;
        v = v * radix + d;
    }
    *out = v;
    return 1;
}

cx_bool cx_parse_i64_radix(cx_str s, cx_u32 radix, cx_i64 lo, cx_i64 hi, cx_i64* out) {
    *out = 0;
    if (s.len == 0) return 0;
    int neg = s.ptr[0] == '-';
    cx_usize skip = neg || s.ptr[0] == '+';
    cx_u64 v;
    if (!parse_radix_digits(s.ptr + skip, s.len - skip, radix, neg ? (cx_u64)0 - (cx_u64)lo : (cx_u64)hi, &v)) return 0;
    *out = neg ? (cx_i64)((cx_u64)0 - v) : (cx_i64)v;
    return 1;
}

cx_bool cx_parse_u64_radix(cx_str s, cx_u32 radix, cx_u64 hi, cx_u64* out) {
    *out = 0;
    if (s.len == 0 || s.ptr[0] == '-') return 0;
    cx_usize skip = s.ptr[0] == '+';
    return parse_radix_digits(s.ptr + skip, s.len - skip, radix, hi, out);
}

/* --- byte & string search ------------------------------------------------------------------ */

cx_usize cx_bytes_rare(const cx_u8* needle, cx_usize n) {
    (void)needle;
    if (n == 0) return 0;
    return 0;
}

cx_usize cx_bytes_find_rare(const cx_u8* hay, cx_usize len, const cx_u8* needle, cx_usize n, cx_usize k) {
    (void)k;
    if (n == 0) return 0;
    if (n > len) return CX_NOT_FOUND;
    cx_u8 first = needle[0];
    cx_usize limit = len - n;
    for (cx_usize i = 0; i <= limit; i++) {
        if (hay[i] == first && (n == 1 || memcmp(hay + i + 1, needle + 1, n - 1) == 0)) return i;
    }
    return CX_NOT_FOUND;
}

cx_usize cx_bytes_find(const cx_u8* hay, cx_usize len, const cx_u8* needle, cx_usize n) {
    return cx_bytes_find_rare(hay, len, needle, n, 0);
}

cx_usize cx_str_find(cx_str hay, cx_str needle) { return cx_bytes_find(hay.ptr, hay.len, needle.ptr, needle.len); }

cx_bool cx_str_contains(cx_str hay, cx_str needle) { return cx_str_find(hay, needle) != CX_NOT_FOUND; }

cx_usize cx_str_find_last(cx_str hay, cx_str needle) {
    if (needle.len == 0) return hay.len;
    if (needle.len > hay.len) return CX_NOT_FOUND;
    for (cx_usize i = hay.len - needle.len + 1; i-- > 0;) {
        if (hay.ptr[i] == needle.ptr[0] && memcmp(hay.ptr + i, needle.ptr, needle.len) == 0) return i;
    }
    return CX_NOT_FOUND;
}

cx_usize cx_bytes_find3(const cx_u8* hay, cx_usize len, cx_usize from, cx_u8 a, cx_u8 b, cx_u8 c) {
    for (cx_usize i = from; i < len; i++) {
        cx_u8 x = hay[i];
        if (x == a || x == b || x == c) return i;
    }
    return len;
}

cx_usize cx_csv_count_rows(const cx_u8* data, cx_usize len, cx_u8 d) {
    cx_csv_scan s = {0, 0, 1, 0};
    cx_csv_scalar(&s, data, 0, len, d);
    return cx_csv_finish(s, data, len);
}

cx_usize cx_bytes_find5(const cx_u8* hay, cx_usize len, cx_usize from, cx_u8 a, cx_u8 b, cx_u8 c, cx_u8 d, cx_u8 e) {
    for (cx_usize i = from; i < len; i++) {
        cx_u8 x = hay[i];
        if (x == a || x == b || x == c || x == d || x == e) return i;
    }
    return len;
}

cx_usize cx_bytes_find_break(const cx_u8* hay, cx_usize len, cx_usize from) {
    const cx_u8* p = hay + from;
    const cx_u8* end = hay + len;
    while (p < end && *p >= 0x1F && *p != 0xC2 && *p != 0xE2) p++;
    return (cx_usize)(p - hay);
}

cx_usize cx_bytes_skip_starters(const cx_u8* hay, cx_usize len, cx_usize from, cx_u8 low, cx_u8 kinds) {
    const cx_u8* p = hay + from;
    const cx_u8* end = hay + len;
    while (p < end) {
        cx_u8 b = *p;
        cx_u8 x = end - p > 1 ? p[1] : 0;
        if (!(b < low || (b & 0xC0) == 0x80 ||
              ((kinds & 1) && ((b >= 0xE5 && b <= 0xE9) || (b == 0xE4 && x >= 0xB8))) ||
              ((kinds & 2) && ((b >= 0xEB && b <= 0xED) || (b == 0xEA && x >= 0xB0))) ||
              ((kinds & 4) && b == 0xE1 && x >= 0xB8 && x <= 0xBB)))
            break;
        p++;
    }
    return (cx_usize)(p - hay);
}

#define RX_ONES 0x0101010101010101ull
#define RX_HIGHS 0x8080808080808080ull
#define RX_HAS_ZERO(v) (((v) - RX_ONES) & ~(v) & RX_HIGHS)
cx_usize cx_rx_skip(const cx_u8* hay, cx_usize len, cx_usize from, const cx_u8* set, cx_u32 count, cx_u32 bytes) {
    if (from >= len) return len;
    const cx_u8* p = hay + from;
    const cx_u8* end = hay + len;
    if (count == 1) {
        const cx_u8* q = (const cx_u8*)memchr(p, (int)(bytes & 0xFF), (cx_usize)(end - p));
        return q ? (cx_usize)(q - hay) : len;
    }
    if (count == 2 || count == 3) {
        cx_u64 a = RX_ONES * (bytes & 0xFF);
        cx_u64 b = RX_ONES * ((bytes >> 8) & 0xFF);
        cx_u64 c = count == 3 ? RX_ONES * ((bytes >> 16) & 0xFF) : b;
        while (end - p >= 8) {
            cx_u64 w;
            memcpy(&w, p, 8);
            if (RX_HAS_ZERO(w ^ a) | RX_HAS_ZERO(w ^ b) | RX_HAS_ZERO(w ^ c)) break;
            p += 8;
        }
    }
    while (p < end && !set[*p]) p++;
    return (cx_usize)(p - hay);
}

cx_usize cx_rx_find_grams(const cx_u8* hay, cx_usize len, cx_usize from, const cx_u8* grams, cx_u32 count, cx_u32 k) {
    if (k == 0 || len < k || from > len - k) return len;
    cx_usize limit = len - k;
    for (cx_usize i = from; i <= limit; i++) {
        for (cx_u32 j = 0; j < count; j++) {
            if (memcmp(hay + i, grams + (cx_usize)j * k, k) == 0) return i;
        }
    }
    return len;
}

cx_usize cx_rx_find_sets(const cx_u8* hay, cx_usize len, cx_usize from, const cx_u8* tables, cx_u32 k) {
    k &= 255;
    if (len < k || from > len - k) return len;
    for (cx_usize i = from; i <= len - k; i++) {
        cx_u8 m = 0xFF;
        for (cx_u32 j = 0; j < k; j++) m &= tables[32 * j + (hay[i + j] & 15)] & tables[32 * j + 16 + (hay[i + j] >> 4)];
        if (m) return i;
    }
    return len;
}
cx_u32 cx_rx_sets_fast(void) { return 0; }

/* --- hash tables (Map, Set, LinkedMap, LinkedSet) ------------------------------------------ */

static cx_u64 read_u64(const cx_u8* p) {
    cx_u64 v;
    memcpy(&v, p, 8);
    return v;
}

static cx_u64 read_u32(const cx_u8* p) {
    cx_u32 v;
    memcpy(&v, p, 4);
    return v;
}

cx_u64 cx_hash_bytes(const cx_u8* p, cx_usize n) {
    cx_u64 h = CX_HASH_SEED ^ ((cx_u64)n * CX_HASH_MUL);
    cx_u64 a, b;
    if (n <= 16) {
        if (n >= 8) {
            a = read_u64(p);
            b = read_u64(p + n - 8);
        } else if (n >= 4) {
            a = read_u32(p);
            b = read_u32(p + n - 4);
        } else if (n > 0) {
            a = ((cx_u64)p[0] << 16) | ((cx_u64)p[n >> 1] << 8) | p[n - 1];
            b = 0;
        } else {
            a = b = 0;
        }
    } else {
        while (n > 16) {
            h = cx_hash_mix(read_u64(p) ^ 0xA0761D6478BD642Full, read_u64(p + 8) ^ h);
            p += 16;
            n -= 16;
        }
        a = read_u64(p + n - 16);
        b = read_u64(p + n - 8);
    }
    return cx_hash_mix(a ^ 0xE7037ED1A0B428DBull, b ^ h);
}

const cx_u8 cx_table_empty[CX_GROUP] = {
    CX_CTRL_EMPTY, CX_CTRL_EMPTY, CX_CTRL_EMPTY, CX_CTRL_EMPTY, CX_CTRL_EMPTY, CX_CTRL_EMPTY, CX_CTRL_EMPTY, CX_CTRL_EMPTY,
    CX_CTRL_EMPTY, CX_CTRL_EMPTY, CX_CTRL_EMPTY, CX_CTRL_EMPTY, CX_CTRL_EMPTY, CX_CTRL_EMPTY, CX_CTRL_EMPTY, CX_CTRL_EMPTY,
};

const cx_u8* cx_table_empty_at = cx_table_empty;

cx_usize cx_table_buckets_for(cx_usize n) {
    if (n < 4) return 4;
    if (n < 8) return 8;
    if (n > ((cx_usize)-1 >> 4)) cx_panic_capacity();
    cx_usize want = n * 8 / 7 + 1, b = 16;
    while (b < want) b *= 2;
    return b;
}

static cx_usize table_slot_bytes(cx_usize buckets, cx_usize size) { return (buckets * size + 15) & ~(cx_usize)15; }

cx_u8* cx_table_alloc(cx_usize buckets, cx_usize size, cx_usize extra) {
    if (buckets > ((cx_usize)-1 >> 2) / (size + 1) || extra > ((cx_usize)-1 >> 2)) cx_panic_capacity();
    cx_usize bytes = table_slot_bytes(buckets, size);
    cx_u8* ctrl = (cx_u8*)cx_alloc(bytes + buckets + CX_GROUP + extra) + bytes;
    memset(ctrl, CX_CTRL_EMPTY, buckets + CX_GROUP);
    return ctrl;
}

void cx_table_free(cx_u8* ctrl, cx_usize buckets, cx_usize size, cx_usize extra) {
    cx_usize bytes = table_slot_bytes(buckets, size);
    cx_free(ctrl - bytes, bytes + buckets + CX_GROUP + extra);
}

/* --- parallel for (sequential on single-threaded wasm32) ----------------------------------- */

/* How many loops this is inside, so what a native target refuses inside one is refused here too. */
static int par_depth;

void cx_parallel(cx_u64 n, void (*body)(void* ctx, cx_u64 begin, cx_u64 end), void* ctx) {
    if (n == 0) return;
    par_depth++;
    body(ctx, 0, n);
    par_depth--;
}

void cx_parallel_on(cx_u64 pool, cx_u64 n, void (*body)(void* ctx, cx_u64 begin, cx_u64 end), void* ctx) {
    (void)pool;
    cx_parallel(n, body, ctx);
}

/* --- std.memory's `Global<T>` (CLX-738) -----------------------------------------------------
 * As on a native target, but with one thread: a cell's value is in it, or lent to the code that
 * took it, whose `take` then gets none, as a callback coming back in does there. A module's
 * exports can be called after `main` returns, so the cells, and what they hold, last as long as
 * the module does. */
struct cx_global {
    struct cx_global* next;
    const void* binary;
    const char* key; /* a literal of the module's, which lasts as long */
    cx_usize size;
    unsigned char* value;
    int state; /* 0 empty, 1 full, 2 lent */
};

static cx_global* g_cells;

static int g_same(const char* a, const char* b) {
    while (*a && *a == *b) a++, b++;
    return *a == *b;
}

static void g_check(const char* at) {
    if (par_depth) {
        cx_panic_text(at, "a `Global` can't be used inside a `parallel for`, since which iteration had its value first "
                          "would depend on timing");
    }
}

cx_global* cx_global_cell(const void* binary, const char* key, cx_usize size, void (*drop)(void*)) {
    (void)drop;
    for (cx_global* g = g_cells; g; g = g->next) {
        if (g->binary == binary && g_same(g->key, key)) return g;
    }
    cx_global* g = (cx_global*)cx_alloc(sizeof *g);
    g->next = g_cells;
    g->binary = binary;
    g->key = key;
    g->size = size;
    g->value = (unsigned char*)cx_alloc(size ? size : 1);
    g->state = 0;
    g_cells = g;
    return g;
}

cx_bool cx_global_take(cx_global* g, void* out, const char* at) {
    g_check(at);
    if (g->state != 1) return 0;
    memcpy(out, g->value, g->size);
    g->state = 2;
    return 1;
}

cx_bool cx_global_put(cx_global* g, void* value, void* old, const char* at) {
    g_check(at);
    cx_bool had = g->state == 1;
    if (had) memcpy(old, g->value, g->size);
    memcpy(g->value, value, g->size);
    g->state = 1;
    return had;
}

void cx_set_workers(cx_usize n) { (void)n; }
cx_usize cx_workers(void) { return 1; }
cx_u64 cx_pool_new(cx_usize threads) { (void)threads; return 1; }
void cx_pool_close(cx_u64 pool) { (void)pool; }

/* --- environment, clock, random ------------------------------------------------------------ */

cx_usize cx_arg_count(void) { return 0; }
const cx_u8* cx_arg(cx_usize i) { (void)i; return (const cx_u8*)""; }
cx_usize cx_arg_len(cx_usize i) { (void)i; return 0; }
cx_i64 cx_env_get(const cx_u8* name, cx_usize n, cx_u8* out, cx_usize cap) {
    (void)name; (void)n; (void)out; (void)cap;
    return -1;
}
cx_u32 cx_env_os(void) { return 5; }          /* "wasm" */
cx_u32 cx_env_arch(void) { return 3; }        /* "wasm32" */
cx_u32 cx_env_native_arch(void) { return 3; } /* "wasm32" */
cx_u32 cx_env_elevated(void) { return 0; }
cx_i64 cx_env_user_id(void) { return -1; }
cx_i64 cx_env_user_name(cx_u8* out, cx_usize cap) { (void)out; (void)cap; return -1; }
const cx_u8* cx_script(void) { return (const cx_u8*)""; }
cx_usize cx_script_len(void) { return 0; }

cx_u64 cx_clock_ns(void) { return 0; }
cx_u64 cx_clock_thread_cpu_ns(void) { return 0; }
cx_i64 cx_clock_unix_ms(void) { return 0; }
cx_i32 cx_clock_local_offset(cx_i64 unix_ms) { (void)unix_ms; return 0; }
cx_i64 cx_clock_zone_abbreviation(cx_i64 unix_ms, cx_u8* out, cx_usize cap) {
    (void)unix_ms; (void)out; (void)cap;
    return -1;
}

void cx_crypto_random(cx_u8* p, cx_usize n) { cx_wasm_random_hook(p, n); }
