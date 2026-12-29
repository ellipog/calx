/* What 32-bit Arm Linux needs that clang, musl and compiler-rt don't have (CLX-936): the 128-bit
 * integer helpers, and a walk of the stack. This file is always compiled to machine code, never with
 * ThinLTO, since calls to the helpers appear only as the machine code is made. */
#include "calx_rt_internal.h"

#if defined(__arm__)

/* The 128-bit integer helpers clang calls for `__int128`. compiler-rt and libgcc have them only where
 * the C type exists by default, which on a 32-bit processor it doesn't: the build turns it on with
 * -fforce-enable-int128. Each has the name and the arguments compiler-rt's has. */

typedef unsigned __int128 u128;
typedef __int128 i128;

typedef union {
    u128 u;
    i128 s;
    struct {
        cx_u64 lo, hi;
    } p;
    cx_u32 w[4]; /* the least significant first */
} wide;

u128 __multi3(u128 a, u128 b) {
    wide x = {.u = a}, y = {.u = b}, r;
    cx_u64 a0 = x.w[0], a1 = x.w[1], b0 = y.w[0], b1 = y.w[1];
    cx_u64 p00 = a0 * b0, p01 = a0 * b1, p10 = a1 * b0, p11 = a1 * b1;
    cx_u64 mid = (p00 >> 32) + (cx_u32)p01 + (cx_u32)p10;
    r.p.lo = (cx_u32)p00 | mid << 32;
    r.p.hi = p11 + (p01 >> 32) + (p10 >> 32) + (mid >> 32) + x.p.lo * y.p.hi + x.p.hi * y.p.lo;
    return r.u;
}

u128 __ashlti3(u128 a, int n) {
    wide x = {.u = a}, r;
    if (n == 0) return a;
    if (n >= 64) {
        r.p.lo = 0;
        r.p.hi = x.p.lo << (n - 64);
    } else {
        r.p.lo = x.p.lo << n;
        r.p.hi = x.p.hi << n | x.p.lo >> (64 - n);
    }
    return r.u;
}

u128 __lshrti3(u128 a, int n) {
    wide x = {.u = a}, r;
    if (n == 0) return a;
    if (n >= 64) {
        r.p.hi = 0;
        r.p.lo = x.p.hi >> (n - 64);
    } else {
        r.p.hi = x.p.hi >> n;
        r.p.lo = x.p.lo >> n | x.p.hi << (64 - n);
    }
    return r.u;
}

i128 __ashrti3(i128 a, int n) {
    wide x = {.s = a}, r;
    if (n == 0) return a;
    if (n >= 64) {
        r.p.hi = (cx_u64)((cx_i64)x.p.hi >> 63);
        r.p.lo = (cx_u64)((cx_i64)x.p.hi >> (n - 64));
    } else {
        r.p.hi = (cx_u64)((cx_i64)x.p.hi >> n);
        r.p.lo = x.p.lo >> n | x.p.hi << (64 - n);
    }
    return r.s;
}

/* Knuth's algorithm D (The Art of Computer Programming, volume 2, 4.3.1) in 32-bit digits. */
u128 __udivmodti4(u128 a, u128 b, u128* rem) {
    wide x = {.u = a}, y = {.u = b}, q = {.u = 0}, r = {.u = 0};
    int n = 4, m = 4;
    while (n > 0 && y.w[n - 1] == 0) n--;
    while (m > 0 && x.w[m - 1] == 0) m--;
    if (n == 0) __builtin_trap(); /* the compiler checks for a zero divisor before it divides */
    if (m < n) {
        if (rem) *rem = a;
        return 0;
    }
    if (n == 1) {
        cx_u64 left = 0;
        for (int i = m - 1; i >= 0; i--) {
            cx_u64 part = left << 32 | x.w[i];
            q.w[i] = (cx_u32)(part / y.w[0]);
            left = part % y.w[0];
        }
        r.w[0] = (cx_u32)left;
        if (rem) *rem = r.u;
        return q.u;
    }
    /* Shifted so the divisor's top digit has its top bit set. */
    int s = __builtin_clz(y.w[n - 1]);
    cx_u32 v[4] = {0}, u[5] = {0};
    for (int i = n - 1; i > 0; i--) v[i] = (cx_u32)(((cx_u64)y.w[i] << 32 | y.w[i - 1]) << s >> 32);
    v[0] = y.w[0] << s;
    u[m] = (cx_u32)((cx_u64)x.w[m - 1] << s >> 32);
    for (int i = m - 1; i > 0; i--) u[i] = (cx_u32)(((cx_u64)x.w[i] << 32 | x.w[i - 1]) << s >> 32);
    u[0] = x.w[0] << s;
    for (int j = m - n; j >= 0; j--) {
        cx_u64 top = (cx_u64)u[j + n] << 32 | u[j + n - 1];
        cx_u64 guess = top / v[n - 1], left = top % v[n - 1];
        while (guess >> 32 || guess * v[n - 2] > (left << 32 | u[j + n - 2])) {
            guess--;
            left += v[n - 1];
            if (left >> 32) break;
        }
        cx_u64 carry = 0;
        cx_i64 diff = 0;
        for (int i = 0; i < n; i++) {
            cx_u64 p = guess * v[i] + carry;
            carry = p >> 32;
            diff += (cx_i64)u[i + j] - (cx_i64)(cx_u32)p;
            u[i + j] = (cx_u32)diff;
            diff >>= 32;
        }
        diff += (cx_i64)u[j + n] - (cx_i64)carry;
        u[j + n] = (cx_u32)diff;
        if (diff < 0) { /* one too many: add the divisor back */
            guess--;
            cx_u64 add = 0;
            for (int i = 0; i < n; i++) {
                add += (cx_u64)u[i + j] + v[i];
                u[i + j] = (cx_u32)add;
                add >>= 32;
            }
            u[j + n] += (cx_u32)add;
        }
        q.w[j] = (cx_u32)guess;
    }
    if (rem) {
        for (int i = 0; i < n; i++) r.w[i] = (cx_u32)(((cx_u64)u[i + 1] << 32 | u[i]) >> s);
        *rem = r.u;
    }
    return q.u;
}

u128 __udivti3(u128 a, u128 b) { return __udivmodti4(a, b, 0); }

u128 __umodti3(u128 a, u128 b) {
    u128 r;
    __udivmodti4(a, b, &r);
    return r;
}

i128 __divti3(i128 a, i128 b) {
    u128 q = __udivmodti4(a < 0 ? -(u128)a : (u128)a, b < 0 ? -(u128)b : (u128)b, 0);
    return (i128)((a < 0) != (b < 0) ? -q : q);
}

i128 __modti3(i128 a, i128 b) {
    u128 r;
    __udivmodti4(a < 0 ? -(u128)a : (u128)a, b < 0 ? -(u128)b : (u128)b, &r);
    return (i128)(a < 0 ? -r : r);
}

/* The calls the thread is in, innermost first, as glibc's `backtrace` gives them, which musl hasn't.
 * The build keeps every function's frame pointer, r11, which points at its caller's, with where it
 * returns to after. musl's own functions have none, but they leave r11 as it was for what they call,
 * so a walk from the runtime misses none of the program's.
 *
 * In the handler of a signal on a stack of its own, the walk goes from that stack to the thread's.
 * The function that was stopped is in no frame there, so `cx_stopped_at`, which the handler sets, is
 * given between the two. */
_Thread_local uintptr_t cx_stopped_at;

int cx_walk_frames(const uintptr_t* fp, uintptr_t low, uintptr_t high, void** frames, int cap) {
    int n = 0;
    while (n < cap && (uintptr_t)fp >= low && (uintptr_t)fp <= high - 8 && (uintptr_t)fp % 4 == 0) {
        uintptr_t next = fp[0], to = fp[1];
        if (!to) break;
        frames[n++] = (void*)to;
        if (next <= (uintptr_t)fp) break;
        fp = (const uintptr_t*)next;
    }
    return n;
}

int cx_backtrace(void** frames, int cap) {
    const uintptr_t* fp = (const uintptr_t*)__builtin_frame_address(0);
    uintptr_t low, high, here = (uintptr_t)fp;
    cx_stack_bounds(&low, &high);
    int n = 0;
    if (here < low || here >= high) {
        /* On the signal's stack, up to the frame that points out of it. */
        while (n < cap) {
            uintptr_t next = fp[0];
            if (next >= low && next < high) break;
            if (!fp[1] || next <= (uintptr_t)fp || next - here > ((uintptr_t)1 << 20)) return n;
            frames[n++] = (void*)fp[1];
            fp = (const uintptr_t*)next;
        }
        if (n < cap && cx_stopped_at) frames[n++] = (void*)(cx_stopped_at + 1);
        fp = (const uintptr_t*)fp[0];
    }
    return n + cx_walk_frames(fp, low, high, frames + n, cap - n);
}

#endif
