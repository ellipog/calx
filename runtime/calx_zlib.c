/* zlib, gzip and raw deflate streams, behind std.zlib (D118). Linked only into programs that call
 * them. Written from RFC 1950 (zlib), RFC 1951 (deflate) and RFC 1952 (gzip). Vanilla compresses
 * packets over its threshold and region-file chunks with zlib, and NBT files with gzip, all at
 * Java's default level, 6.
 *
 * Inflating takes the whole input at once and writes straight into the caller's list, asking for
 * more room when it runs out. It accepts the streams zlib accepts, which is what Java's Inflater
 * is, and where the output is all the room there is, it stops where zlib stops, so a packet
 * vanilla takes, Calcite takes. Each code of up to 10 bits (8 for distances) is one look-up, with
 * a second table for longer ones. The bits come 56 or more at a time from one 8-byte load, and a
 * match is copied 8 bytes at a time.
 *
 * Deflating takes the whole input too. It finds matches through chains of the earlier positions
 * whose first four bytes hash the same, comparing 8 bytes at a time. At levels 4 to 9 it also
 * finds matches of three bytes, through a table of the last position with each three bytes'
 * hash, and the match at the last match's distance, and before taking a match it looks for a
 * better one at the next position, as libdeflate does: half as hard, and better by its length
 * less what its distance costs. Those levels end a block where the kinds of symbols change, as
 * libdeflate's heuristic finds it. Each block of up
 * to BLOCK_SYMS symbols gets its own Huffman code, the fixed code, or no code, whichever is
 * shortest.
 *
 * Words are read and written little-endian, as every target Calx has is.
 *
 * The lazy levels' parse, their search depths and lengths, and `block_should_end`, are written
 * after libdeflate's (CLX-131), whose notice follows:
 *
 * Copyright 2016 Eric Biggers
 * Copyright 2024 Google LLC
 *
 * Permission is hereby granted, free of charge, to any person obtaining a copy of this software
 * and associated documentation files (the "Software"), to deal in the Software without
 * restriction, including without limitation the rights to use, copy, modify, merge, publish,
 * distribute, sublicense, and/or sell copies of the Software, and to permit persons to whom the
 * Software is furnished to do so, subject to the following conditions:
 *
 * The above copyright notice and this permission notice shall be included in all copies or
 * substantial portions of the Software.
 *
 * THE SOFTWARE IS PROVIDED "AS IS", WITHOUT WARRANTY OF ANY KIND, EXPRESS OR IMPLIED, INCLUDING
 * BUT NOT LIMITED TO THE WARRANTIES OF MERCHANTABILITY, FITNESS FOR A PARTICULAR PURPOSE AND
 * NONINFRINGEMENT. IN NO EVENT SHALL THE AUTHORS OR COPYRIGHT HOLDERS BE LIABLE FOR ANY CLAIM,
 * DAMAGES OR OTHER LIABILITY, WHETHER IN AN ACTION OF CONTRACT, TORT OR OTHERWISE, ARISING FROM,
 * OUT OF OR IN CONNECTION WITH THE SOFTWARE OR THE USE OR OTHER DEALINGS IN THE SOFTWARE. */
#include "calx_rt.h"

#ifndef __wasm__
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
#endif
#endif

#if defined(__x86_64__) || defined(_M_X64)
#include <cpuid.h>
#include <immintrin.h>
#define CX_X86 1
#endif
#if defined(__aarch64__) || defined(_M_ARM64)
#include <arm_acle.h>
#include <arm_neon.h>
#define CX_ARM 1
#endif
#include "calx_probe.h"

#if defined(__BYTE_ORDER__) && __BYTE_ORDER__ != __ORDER_LITTLE_ENDIAN__
#error "calx_zlib.c reads and writes words as little-endian"
#endif

static inline cx_u64 load64(const cx_u8* p) {
    cx_u64 v;
    memcpy(&v, p, 8);
    return v;
}
static inline cx_u32 load32(const cx_u8* p) {
    cx_u32 v;
    memcpy(&v, p, 4);
    return v;
}
static inline void store64(cx_u8* p, cx_u64 v) { memcpy(p, &v, 8); }

/* Runs `init` once, for tables that every thread then only reads. */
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

/* --- checksums ------------------------------------------------------------------------------ */

/* CRC-32 eight bytes a step: crc_table[k][b] is the CRC of byte b followed by k zero bytes. */
static cx_u32 crc_table[8][256];
static cx_u32 crc_ready;

static void crc_init(void) {
    for (cx_u32 b = 0; b < 256; b++) {
        cx_u32 c = b;
        for (int k = 0; k < 8; k++) c = c & 1 ? (c >> 1) ^ 0xEDB88320u : c >> 1;
        crc_table[0][b] = c;
    }
    for (cx_u32 b = 0; b < 256; b++)
        for (int k = 1; k < 8; k++) crc_table[k][b] = (crc_table[k - 1][b] >> 8) ^ crc_table[0][crc_table[k - 1][b] & 0xff];
}

#ifdef CX_ARM
/* CRC-32 with Arm64's CRC32 instructions, which are gzip's polynomial, reflected as zlib's
 * table is: eight bytes an instruction (CLX-281). Four go in a row, each waiting on the last,
 * which is still several times the table's speed. Below 64 bytes, and after crc32_pmull. */
__attribute__((target("crc"))) static cx_u32 crc32_arm(cx_u32 crc, const cx_u8* p, cx_usize n) {
    while (n && ((uintptr_t)p & 7)) {
        crc = __crc32b(crc, *p++);
        n--;
    }
    while (n >= 32) {
        crc = __crc32d(crc, load64(p));
        crc = __crc32d(crc, load64(p + 8));
        crc = __crc32d(crc, load64(p + 16));
        crc = __crc32d(crc, load64(p + 24));
        p += 32;
        n -= 32;
    }
    while (n >= 8) {
        crc = __crc32d(crc, load64(p));
        p += 8;
        n -= 8;
    }
    while (n--) crc = __crc32b(crc, *p++);
    return crc;
}
#endif

/* The CRC's register, before it's inverted, carried over the bytes by the tables. */
static cx_u32 crc_tables(cx_u32 crc, const cx_u8* p, cx_usize n) {
    while (n >= 8) {
        cx_u64 v = load64(p) ^ crc;
        crc = crc_table[7][v & 0xff] ^ crc_table[6][v >> 8 & 0xff] ^ crc_table[5][v >> 16 & 0xff] ^ crc_table[4][v >> 24 & 0xff] ^
              crc_table[3][v >> 32 & 0xff] ^ crc_table[2][v >> 40 & 0xff] ^ crc_table[1][v >> 48 & 0xff] ^ crc_table[0][v >> 56];
        p += 8;
        n -= 8;
    }
    while (n--) crc = (crc >> 8) ^ crc_table[0][(crc ^ *p++) & 0xff];
    return crc;
}

#ifdef CX_ARM
/* From 64 bytes on, crc32_clmul's folds, below, with Arm64's PMULL, which comes with its AES
 * instructions, and the same constants: four lanes take 64 bytes in about the time the CRC32
 * instructions, each waiting on the last, take 8 to 16. The last 16 bytes and what's after them
 * go through the CRC32 instructions where there are some, else the tables (CLX-281). */
static inline uint64x2_t crc_load(const cx_u8* p) { return vreinterpretq_u64_u8(vld1q_u8(p)); }

__attribute__((target("aes"))) static inline uint64x2_t crc_fold(uint64x2_t x, uint64x2_t k, uint64x2_t y) {
    poly64x2_t px = vreinterpretq_p64_u64(x), pk = vreinterpretq_p64_u64(k);
    uint64x2_t lo = vreinterpretq_u64_p128(vmull_p64(vgetq_lane_p64(px, 0), vgetq_lane_p64(pk, 0)));
    uint64x2_t hi = vreinterpretq_u64_p128(vmull_high_p64(px, pk));
    return veorq_u64(veorq_u64(lo, hi), y);
}

/* From 128 bytes, eight lanes, 128 bytes a step, then folded onto four, 64 bytes on: each lane
 * waits on its multiply and two adds in a row, which four lanes couldn't hide on an Apple M1.
 * Eight took it from 21 to 35 GB/s there, where Apple's zlib does 26 (CLX-288). */
__attribute__((target("aes"))) static cx_u32 crc32_pmull(cx_u32 crc, const cx_u8* p, cx_usize n, int has_crc32) {
    static const cx_u64 ks[10] = {0x653d982200000000ull, 0xcad38e8f00000000ull, 0x69ccfc0d00000000ull, 0x2a28386200000000ull,
                                  0x9570d49500000000ull, 0x01b5fd1d00000000ull, 0x65673b4600000000ull, 0x9ba54c6f00000000ull,
                                  0x7d657a1000000000ull, 0x7406fa9500000000ull};
    const uint64x2_t k64 = vld1q_u64(ks), k48 = vld1q_u64(ks + 2), k32 = vld1q_u64(ks + 4), k16 = vld1q_u64(ks + 6);
    const uint64x2_t first = vcombine_u64(vcreate_u64(crc), vcreate_u64(0));
    uint64x2_t a, b, c, d;
    if (n >= 128) {
        const uint64x2_t k128 = vld1q_u64(ks + 8);
        uint64x2_t x[8];
        for (int i = 0; i < 8; i++) x[i] = crc_load(p + 16 * i);
        x[0] = veorq_u64(x[0], first);
        p += 128;
        n -= 128;
        while (n >= 128) {
            for (int i = 0; i < 8; i++) x[i] = crc_fold(x[i], k128, crc_load(p + 16 * i));
            p += 128;
            n -= 128;
        }
        a = crc_fold(x[0], k64, x[4]);
        b = crc_fold(x[1], k64, x[5]);
        c = crc_fold(x[2], k64, x[6]);
        d = crc_fold(x[3], k64, x[7]);
    } else {
        a = veorq_u64(crc_load(p), first);
        b = crc_load(p + 16);
        c = crc_load(p + 32);
        d = crc_load(p + 48);
        p += 64;
        n -= 64;
    }
    while (n >= 64) {
        a = crc_fold(a, k64, crc_load(p));
        b = crc_fold(b, k64, crc_load(p + 16));
        c = crc_fold(c, k64, crc_load(p + 32));
        d = crc_fold(d, k64, crc_load(p + 48));
        p += 64;
        n -= 64;
    }
    uint64x2_t x = crc_fold(a, k48, crc_fold(b, k32, crc_fold(c, k16, d)));
    while (n >= 16) {
        x = crc_fold(x, k16, crc_load(p));
        p += 16;
        n -= 16;
    }
    cx_u8 last[16];
    vst1q_u8(last, vreinterpretq_u8_u64(x));
    if (has_crc32) return crc32_arm(crc32_arm(0, last, 16), p, n);
    return crc_tables(crc_tables(0, last, 16), p, n);
}
#endif

#ifdef CX_X86
/* Whether the processor has PCLMULQDQ. It's asked once, as cpuid traps out to a hypervisor and
 * costs about a microsecond. */
static int clmul_ok(void) {
    static int known = -1; /* threads that race here store the same answer */
    int k = __atomic_load_n(&known, __ATOMIC_RELAXED);
    if (k < 0) {
        unsigned a, b, c, d;
        k = __get_cpuid(1, &a, &b, &c, &d) && (c >> 1 & 1);
        __atomic_store_n(&known, k, __ATOMIC_RELAXED);
    }
    return k;
}

/* One 16-byte lane folded forward and added to `y`. */
__attribute__((target("pclmul"))) static inline __m128i crc_fold(__m128i x, __m128i k, __m128i y) {
    return _mm_xor_si128(_mm_xor_si128(_mm_clmulepi64_si128(x, k, 0x00), _mm_clmulepi64_si128(x, k, 0x11)), y);
}

/* The register over n bytes, n at least 64, with carry-less multiplies: the folds of calx_xz.c's
 * CRC-64, four lanes 64 bytes at a time and then one, with the constants x^(8d+63) and x^(8d-1)
 * modulo gzip's polynomial, bit-reversed, to fold a lane d bytes on. A remainder has degree under
 * 32, so each is in its constant's top half. The last 16 bytes go through the tables. The tables
 * alone did 2.6 GB/s on an i9-13900K, a fifth of what Python's zlib does there (CLX-281). */
__attribute__((target("pclmul"))) static cx_u32 crc32_clmul(cx_u32 crc, const cx_u8* p, cx_usize n) {
    const __m128i k64 = _mm_set_epi64x((long long)0xcad38e8f00000000ull, (long long)0x653d982200000000ull);
    const __m128i k48 = _mm_set_epi64x((long long)0x2a28386200000000ull, (long long)0x69ccfc0d00000000ull);
    const __m128i k32 = _mm_set_epi64x((long long)0x01b5fd1d00000000ull, (long long)0x9570d49500000000ull);
    const __m128i k16 = _mm_set_epi64x((long long)0x9ba54c6f00000000ull, (long long)0x65673b4600000000ull);
    __m128i a = _mm_xor_si128(_mm_loadu_si128((const __m128i*)p), _mm_cvtsi32_si128((int)crc));
    __m128i b = _mm_loadu_si128((const __m128i*)(p + 16));
    __m128i c = _mm_loadu_si128((const __m128i*)(p + 32));
    __m128i d = _mm_loadu_si128((const __m128i*)(p + 48));
    p += 64;
    n -= 64;
    while (n >= 64) {
        a = crc_fold(a, k64, _mm_loadu_si128((const __m128i*)p));
        b = crc_fold(b, k64, _mm_loadu_si128((const __m128i*)(p + 16)));
        c = crc_fold(c, k64, _mm_loadu_si128((const __m128i*)(p + 32)));
        d = crc_fold(d, k64, _mm_loadu_si128((const __m128i*)(p + 48)));
        p += 64;
        n -= 64;
    }
    __m128i x = crc_fold(a, k48, crc_fold(b, k32, crc_fold(c, k16, d)));
    while (n >= 16) {
        x = crc_fold(x, k16, _mm_loadu_si128((const __m128i*)p));
        p += 16;
        n -= 16;
    }
    cx_u8 last[16];
    _mm_storeu_si128((__m128i*)last, x);
    return crc_tables(crc_tables(0, last, 16), p, n);
}
#endif

cx_u32 cx_zlib_crc32(cx_u32 crc, const cx_u8* p, cx_usize n) {
#ifdef CX_ARM
    const cx_u32 arm = cx_arm_features();
    if (n >= 64 && (arm & CX_ARM_AES)) {
        if (!(arm & CX_ARM_CRC32)) once(&crc_ready, crc_init);
        return ~crc32_pmull(~crc, p, n, (arm & CX_ARM_CRC32) != 0);
    }
    if (arm & CX_ARM_CRC32) return ~crc32_arm(~crc, p, n);
#endif
    once(&crc_ready, crc_init);
#ifdef CX_X86
    if (n >= 64 && clmul_ok()) return ~crc32_clmul(~crc, p, n);
#endif
    return ~crc_tables(~crc, p, n);
}

#ifdef CX_X86
/* Whether the processor has AVX2 and the system saves its registers: 1 no, 2 yes, 0 not yet
 * asked. Asking twice gives the same answer, so threads may race to ask. */
static cx_u32 avx2_state;

static int avx2(void) {
    cx_u32 s = __atomic_load_n(&avx2_state, __ATOMIC_RELAXED);
    if (s) return s == 2;
    unsigned a, b, c, d, lo, hi;
    int yes = 0;
    if (__get_cpuid(1, &a, &b, &c, &d) && c >> 27 & 1 && c >> 28 & 1) {
        __asm__ volatile("xgetbv" : "=a"(lo), "=d"(hi) : "c"(0));
        if ((lo & 6) == 6 && __get_cpuid_count(7, 0, &a, &b, &c, &d)) yes = b >> 5 & 1;
    }
    __atomic_store_n(&avx2_state, yes ? 2u : 1u, __ATOMIC_RELAXED);
    return yes;
}

/* Adler-32 32 bytes a step. Over a block of bytes x0..x31, a grows by their sum and b by 32 times
 * a as it was, plus 32 x0 + 31 x1 + ... + x31. The sums of the bytes go in 64-bit lanes, the
 * weighted sums in 32-bit lanes, and the sum of a before each block in a third, all added up
 * once per 5536 bytes, which is as far as the 32-bit lanes are safe. */
__attribute__((target("avx2"))) static cx_u32 adler32_avx2(cx_u32 a, cx_u32 b, const cx_u8* p, cx_usize n, cx_usize* left) {
    const __m256i weights = _mm256_setr_epi8(32, 31, 30, 29, 28, 27, 26, 25, 24, 23, 22, 21, 20, 19, 18, 17, 16, 15, 14, 13, 12, 11,
                                             10, 9, 8, 7, 6, 5, 4, 3, 2, 1);
    const __m256i ones = _mm256_set1_epi16(1), zero = _mm256_setzero_si256();
    while (n >= 32) {
        cx_usize blocks = n / 32 < 173 ? n / 32 : 173;
        n -= blocks * 32;
        __m256i sum = zero, before = zero, weighted = zero;
        for (cx_usize k = 0; k < blocks; k++) {
            __m256i v = _mm256_loadu_si256((const __m256i*)p);
            before = _mm256_add_epi64(before, sum);
            sum = _mm256_add_epi64(sum, _mm256_sad_epu8(v, zero));
            weighted = _mm256_add_epi32(weighted, _mm256_madd_epi16(_mm256_maddubs_epi16(v, weights), ones));
            p += 32;
        }
        cx_u64 lanes[4], s = 0, sb = 0, w = 0;
        cx_u32 wl[8];
        _mm256_storeu_si256((__m256i*)lanes, sum);
        for (int i = 0; i < 4; i++) s += lanes[i];
        _mm256_storeu_si256((__m256i*)lanes, before);
        for (int i = 0; i < 4; i++) sb += lanes[i];
        _mm256_storeu_si256((__m256i*)wl, weighted);
        for (int i = 0; i < 8; i++) w += wl[i];
        b = (cx_u32)((b + (cx_u64)a * 32 * blocks + 32 * sb + w) % 65521);
        a = (cx_u32)((a + s) % 65521);
    }
    *left = n;
    return b << 16 | a;
}
#endif

#ifdef CX_ARM
/* CLX-281: Adler-32 32 bytes a step with NEON, which every Arm64 processor has. The weighted sum
 * is worked out once a stretch rather than each step: each step adds its bytes to 32 column sums,
 * in 16-bit lanes, and at the stretch's end column i is multiplied by 32 - i. The bytes' sum goes
 * in 32-bit lanes and the sum of it before each step in another. A stretch is 256 steps, the most
 * a column holds: 256 * 255 is under 2^16. */
static cx_u32 adler32_neon(cx_u32 a, cx_u32 b, const cx_u8* p, cx_usize n, cx_usize* left) {
    static const cx_u16 weight[32] = {32, 31, 30, 29, 28, 27, 26, 25, 24, 23, 22, 21, 20, 19, 18, 17,
                                      16, 15, 14, 13, 12, 11, 10, 9, 8, 7, 6, 5, 4, 3, 2, 1};
    while (n >= 32) {
        cx_usize steps = n / 32 < 256 ? n / 32 : 256;
        n -= steps * 32;
        uint32x4_t sum = vdupq_n_u32(0), before = vdupq_n_u32(0);
        uint16x8_t c0 = vdupq_n_u16(0), c1 = c0, c2 = c0, c3 = c0;
        for (cx_usize k = 0; k < steps; k++) {
            uint8x16_t v0 = vld1q_u8(p), v1 = vld1q_u8(p + 16);
            before = vaddq_u32(before, sum);
            sum = vpadalq_u16(sum, vpadalq_u8(vpaddlq_u8(v0), v1));
            c0 = vaddw_u8(c0, vget_low_u8(v0));
            c1 = vaddw_high_u8(c1, v0);
            c2 = vaddw_u8(c2, vget_low_u8(v1));
            c3 = vaddw_high_u8(c3, v1);
            p += 32;
        }
        uint16x8_t w0 = vld1q_u16(weight), w1 = vld1q_u16(weight + 8), w2 = vld1q_u16(weight + 16), w3 = vld1q_u16(weight + 24);
        uint32x4_t wt = vmull_u16(vget_low_u16(c0), vget_low_u16(w0));
        wt = vmlal_high_u16(wt, c0, w0);
        wt = vmlal_u16(wt, vget_low_u16(c1), vget_low_u16(w1));
        wt = vmlal_high_u16(wt, c1, w1);
        wt = vmlal_u16(wt, vget_low_u16(c2), vget_low_u16(w2));
        wt = vmlal_high_u16(wt, c2, w2);
        wt = vmlal_u16(wt, vget_low_u16(c3), vget_low_u16(w3));
        wt = vmlal_high_u16(wt, c3, w3);
        cx_u64 s = vaddvq_u32(sum), sb = vaddvq_u32(before), w = vaddvq_u32(wt);
        b = (cx_u32)((b + (cx_u64)a * 32 * steps + 32 * sb + w) % 65521);
        a = (cx_u32)((a + s) % 65521);
    }
    *left = n;
    return b << 16 | a;
}
#endif

/* Adler-32. 5552 bytes is the most that can be summed before the 32-bit sums could overflow, so
 * the remainders are taken once per 5552 bytes. */
cx_u32 cx_zlib_adler32(cx_u32 adler, const cx_u8* p, cx_usize n) {
    cx_u32 a = adler & 0xffff, b = adler >> 16;
#ifdef CX_X86
    if (n >= 64 && avx2()) {
        cx_usize left;
        cx_u32 r = adler32_avx2(a, b, p, n, &left);
        p += n - left, n = left;
        a = r & 0xffff, b = r >> 16;
    }
#elif defined(CX_ARM)
    if (n >= 64) {
        cx_usize left;
        cx_u32 r = adler32_neon(a, b, p, n, &left);
        p += n - left, n = left;
        a = r & 0xffff, b = r >> 16;
    }
#endif
    while (n) {
        cx_usize k = n < 5552 ? n : 5552;
        n -= k;
        while (k >= 8) {
            a += p[0], b += a;
            a += p[1], b += a;
            a += p[2], b += a;
            a += p[3], b += a;
            a += p[4], b += a;
            a += p[5], b += a;
            a += p[6], b += a;
            a += p[7], b += a;
            p += 8;
            k -= 8;
        }
        while (k--) a += *p++, b += a;
        a %= 65521;
        b %= 65521;
    }
    return b << 16 | a;
}

/* --- the tables deflate defines --------------------------------------------------------------- */

/* Length codes 257 to 285 and distance codes 0 to 29: the first value of each, and how many
 * extra bits follow it. Worked out from RFC 1951's rule rather than copied out. */
static cx_u16 len_base[29], dist_base[30];
static cx_u8 len_extra[29], dist_extra[30];
/* For deflating: the length code (less 257) for each length less 3, and the distance code for
 * each distance less 1, as dist_code reads it. */
static cx_u8 len_code[256], dist_codes[512];

/* The order the code length code's lengths come in. */
static const cx_u8 cl_order[19] = {16, 17, 18, 0, 8, 7, 9, 6, 10, 5, 11, 4, 12, 3, 13, 2, 14, 1, 15};

static inline cx_u32 dist_code(cx_u32 d) { return d <= 256 ? dist_codes[d - 1] : dist_codes[256 + ((d - 1) >> 7)]; }

/* --- inflating ------------------------------------------------------------------------------ */

#define LBITS 11       /* with pairs of literals and whole matches */
#define LBITS_SMALL 10   /* where filling a table takes longer: with less than SMALL_IN left, or after a block under SHORT_BLOCK */
#define SMALL_IN 3072
#define SHORT_BLOCK 1024
#define DBITS 8
/* Enough for any code zlib accepts. A code with a second table is complete, and so is what each
 * second table has of it, so a table of 2^b entries, which is as long as its longest code needs,
 * has b + 1 codes or more. With at most 288 codes and b at most 15 - root, the second tables have
 * 288 * 2^(15 - root) / (16 - root) entries at most, and distances the same with 32. */
#define LT_SIZE (2048 + 288 * 16 / 5)
#define DT_SIZE (256 + 32 * 128 / 8)

/* A table entry. Bits 0 to 5 are all the bits it takes, extra bits with them, and bits 8 to 11
 * those of the code alone, or of the codes and extra bits before a distance's extra bits. Bits 16
 * to 31 are the value: the first length or distance of the code, or one or two literals, the first
 * one lower. For a pointer to a second table, the value is where it starts, and bits 8 to 11 are its
 * bits.
 *
 * A table of literals and lengths has more in one entry where the bits looked up have all of its
 * codes: two literals (bits 8 to 11 are then the first one's), or a match of up to 32 bytes that
 * doesn't overlap itself, with the value for its distance. Bits 6 and 7 count the literals, and
 * bits 32 to 37 the bytes that literals or a whole match make. Doing literals and short matches
 * alike, with no branch between them, is how Blood's inflate does it
 * (https://github.com/anomalyco/blood, MIT license, Copyright (c) 2026 Anomaly). */
typedef cx_u64 entry;
#define F_LIT (3u << 6)
#define F_ONE (1u << 6)
#define F_STEP (1u << 12) /* literals or a whole match */
#define F_SUB (1u << 13)
#define F_BAD (1u << 14)
#define F_EOB (1u << 15)
#define TAKES(e) ((cx_u32)(e) & 63)
#define CODE_BITS(e) ((cx_u32)(e) >> 8 & 15)
#define LITERALS(e) ((cx_u32)(e) >> 6 & 3)
#define MAKES(e) ((cx_u32)((e) >> 32))
#define WHOLE_MAX 32
/* So that after two entries, the 56 bits that a refill gives still have the next one's. */
#define WHOLE_TAKES 22
#define LOW(v, k) ((v) & (((cx_u64)1 << (k)) - 1))
/* What an entry `e` that isn't a literal stands for, with its extra bits, which follow the code. */
#define VALUE(e, v) (((cx_u32)(e) >> 16) + (cx_u32)(LOW(v, TAKES(e)) >> CODE_BITS(e)))
/* The entry in the second table that `e` points to. */
#define SECOND(t, e, v, root) ((t)[((cx_u32)(e) >> 16) + (cx_u32)LOW((v) >> (root), CODE_BITS(e))])

enum { K_CODES, K_LENS, K_DISTS };

static entry fixed_lt[1 << LBITS];
static entry fixed_dt[1 << DBITS];
/* For deflating with the fixed code: each symbol's code, reversed so it goes out first bit first,
 * and its length. */
static cx_u16 fixed_lcode[288], fixed_dcode[30];
static cx_u8 fixed_llen[288], fixed_dlen[30];
static cx_u32 tables_ready;

static void make_codes(const cx_u8* lens, int n, cx_u16* codes);

static cx_u32 reverse(cx_u32 code, int len) {
    if (!len) return 0;
#ifdef __has_builtin
#if __has_builtin(__builtin_bitreverse32)
    return __builtin_bitreverse32(code) >> (32 - len);
#endif
#endif
    cx_u32 r = 0;
    while (len--) {
        r = r << 1 | (code & 1);
        code >>= 1;
    }
    return r;
}

/* The entry of a symbol whose code has `l` bits. */
static entry symbol_entry(int kind, int s, int l) {
    cx_u32 code = (cx_u32)l << 8 | (cx_u32)l;
    if (kind == K_CODES) return (cx_u32)s << 16 | code;
    if (kind == K_LENS) {
        /* A second byte that isn't written keeps the copy in `step_out` off the last 256 bytes, which
         * can still be on their way to memory. */
        if (s < 256) return (cx_u64)1 << 32 | F_STEP | F_ONE | 1u << 24 | (cx_u32)s << 16 | code;
        if (s == 256) return F_EOB | code;
        if (s < 286) return ((cx_u32)len_base[s - 257] << 16 | code) + len_extra[s - 257];
        return F_BAD | code;
    }
    if (s < 30) return ((cx_u32)dist_base[s] << 16 | code) + dist_extra[s];
    return F_BAD | code;
}

/* Fills `t` for the canonical code with these lengths, looking `root` bits up at once. Returns
 * whether zlib accepts the lengths. No code may be over-subscribed. One that doesn't use every
 * bit pattern is accepted only if its longest code is one bit, for lengths or distances. A code
 * with no symbols at all is accepted too: for distances it's a block with no matches, and for
 * the code length code zlib reads every pattern as a length of 0 in one bit, so it's that here,
 * and the block fails later for having no end. Patterns no code has are F_BAD. `pattern` gets the
 * bits of each symbol whose code has `root` or fewer. */
static int build(entry* t, int root, const cx_u8* lens, int n, int kind, cx_u16* pattern) {
    cx_u16 count[16] = {0};
    for (int s = 0; s < n; s++) count[lens[s]]++;
    int max = 15;
    while (max > 0 && count[max] == 0) max--;
    cx_u32 size = 1u << root;
    if (max == 0) {
        for (cx_u32 i = 0; i < size; i++) t[i] = kind == K_CODES ? 1 : F_BAD | 1 << 8 | 1;
        return kind != K_LENS;
    }
    int left = 1;
    for (int len = 1; len <= 15; len++) {
        left = (left << 1) - count[len];
        if (left < 0) return 0;
    }
    if (left > 0 && (kind == K_CODES || max != 1)) return 0;
    cx_u16 offs[16], sorted[288];
    offs[1] = 0;
    for (int len = 1; len < 15; len++) offs[len + 1] = offs[len] + count[len];
    for (int s = 0; s < n; s++)
        if (lens[s]) sorted[offs[lens[s]]++] = (cx_u16)s;
    int total = n - count[0];
    cx_u32 code = 0, next = size, prefix = ~0u, sub = 0, sub_bits = 0, cur = 2;
    int prev = lens[sorted[0]], i = 0;
    /* Codes up to `root` bits: each length's go into a table of 2^length entries, which is then
     * doubled for the next length, so a short code is copied rather than stored once for each
     * entry it fills. What no code fills stays F_BAD. */
    t[0] = t[1] = F_BAD | 1 << 8 | 1;
    for (int l = 1; l <= root; l++) {
        if (l > 1) {
            memcpy(t + cur, t, cur * sizeof t[0]);
            cur <<= 1;
        }
        for (; i < total && lens[sorted[i]] == l; i++) {
            if (i > 0) code = (code + 1) << (l - prev);
            prev = l;
            cx_u32 r = reverse(code, l);
            pattern[sorted[i]] = (cx_u16)r;
            t[r] = symbol_entry(kind, sorted[i], l);
        }
    }
    for (; i < total; i++) {
        int l = lens[sorted[i]];
        if (i > 0) code = (code + 1) << (l - prev);
        prev = l;
        cx_u32 r = reverse(code, l);
        entry e = symbol_entry(kind, sorted[i], l);
        if ((r & (size - 1)) != prefix) {
            /* The codes under this prefix come next in order: the table must reach the longest. */
            int longest = l, lj = l;
            cx_u32 c = code;
            for (int j = i + 1; j < total; j++) {
                int len = lens[sorted[j]];
                c = (c + 1) << (len - lj);
                lj = len;
                if (c >> (len - root) != code >> (l - root)) break;
                longest = len;
            }
            prefix = r & (size - 1);
            sub = next;
            sub_bits = (cx_u32)(longest - root);
            next += 1u << sub_bits;
            t[prefix] = F_SUB | sub << 16 | sub_bits << 8 | (cx_u32)root;
        }
        for (cx_u32 k = r >> root; k < 1u << sub_bits; k += 1u << (l - root)) t[sub + k] = e;
    }
    return 1;
}

/* Puts what follows a literal or a length into its entry of a table with LBITS, where the bits
 * looked up have all of it. `lens` and `pattern` are the `n` symbols' that `t` was built from. */
static void join(entry* t, const cx_u8* lens, const cx_u16* pattern, int n, const entry* dt) {
    cx_u32 least = 16;
    for (int s = 0; s < 256; s++)
        if (lens[s] && lens[s] < least) least = lens[s];
    for (int s = 0; s < 256; s++) {
        cx_u32 k = lens[s];
        if (!k || k + least > LBITS) continue;
        for (cx_u32 j = 0; j < 1u << (LBITS - k); j++) {
            /* The entry may have a pair already, which still has its first literal. */
            entry f = t[j];
            cx_u32 both = k + CODE_BITS(f);
            if ((f & F_LIT) && both <= LBITS)
                t[pattern[s] | j << k] = (cx_u64)2 << 32 | ((cx_u32)f >> 16 & 255) << 24 | (cx_u32)s << 16 | k << 8 | F_STEP | 2 * F_ONE | both;
        }
    }
    for (int s = 257; s < n && s < 286; s++) {
        cx_u32 x = len_extra[s - 257], k = lens[s] + x;
        if (!lens[s] || k >= LBITS) continue;
        for (cx_u32 more = 0; more < 1u << x; more++) {
            cx_u32 len = len_base[s - 257] + more, first = pattern[s] | more << lens[s];
            if (len > WHOLE_MAX) break;
            for (cx_u32 j = 0; j < 1u << (LBITS - k); j++) {
                entry d = dt[j & ((1u << DBITS) - 1)];
                cx_u32 codes = k + CODE_BITS(d), takes = k + TAKES(d), dist = (cx_u32)d >> 16;
                if ((d & (F_SUB | F_BAD)) || codes > LBITS || takes > WHOLE_TAKES || dist < len) continue;
                t[first | j << k] = (cx_u64)len << 32 | dist << 16 | codes << 8 | F_STEP | takes;
            }
        }
    }
}

static void tables_init(void) {
    cx_u32 b = 3;
    for (int c = 0; c < 28; c++) {
        len_extra[c] = (cx_u8)(c < 8 ? 0 : (c - 4) / 4);
        len_base[c] = (cx_u16)b;
        for (cx_u32 k = 0; k < 1u << len_extra[c]; k++) len_code[b - 3 + k] = (cx_u8)c;
        b += 1u << len_extra[c];
    }
    len_base[28] = 258, len_extra[28] = 0, len_code[255] = 28;
    b = 1;
    for (int c = 0; c < 30; c++) {
        dist_extra[c] = (cx_u8)(c < 4 ? 0 : c / 2 - 1);
        dist_base[c] = (cx_u16)b;
        for (cx_u32 k = 0; k < 1u << dist_extra[c]; k++) {
            cx_u32 d = b - 1 + k;
            if (d < 256) dist_codes[d] = (cx_u8)c;
            else dist_codes[256 + (d >> 7)] = (cx_u8)c;
        }
        b += 1u << dist_extra[c];
    }
    cx_u8 lens[288], dlens[32];
    cx_u16 pattern[288], dpattern[32];
    for (int s = 0; s < 288; s++) lens[s] = s < 144 ? 8 : s < 256 ? 9 : s < 280 ? 7 : 8;
    build(fixed_lt, LBITS, lens, 288, K_LENS, pattern);
    for (int s = 0; s < 288; s++) fixed_llen[s] = lens[s];
    make_codes(lens, 288, fixed_lcode);
    for (int s = 0; s < 32; s++) dlens[s] = 5;
    build(fixed_dt, DBITS, dlens, 32, K_DISTS, dpattern);
    join(fixed_lt, lens, pattern, 288, fixed_dt);
    for (int s = 0; s < 30; s++) fixed_dlen[s] = 5, fixed_dcode[s] = (cx_u16)reverse((cx_u32)s, 5);
}

enum { S_HEADER, S_BLOCK, S_STORED, S_CODES, S_TRAILER, S_DONE };
enum { F_ZLIB, F_GZIP, F_RAW };

typedef struct {
    entry lt[LT_SIZE];
    entry dt[DT_SIZE];
    cx_u64 bits;        /* bits read from the input and not yet used, first bit lowest */
    cx_usize at;        /* the next input byte to read */
    cx_usize start;     /* where this stream's output starts in the list: no distance reaches before */
    cx_usize len;       /* where the next byte goes */
    cx_usize checked;   /* the output before this is in `check` */
    cx_usize stored;    /* bytes left in a stored block */
    cx_u32 nbits;       /* how many of `bits` are the input's */
    cx_u32 overrun;     /* zero bytes put in `bits` past the end of the input */
    cx_u32 format, stage, last, fixed;
    cx_u32 root;        /* the bits `lt` is looked up with */
    cx_u32 blocks;      /* dynamic blocks so far */
    cx_usize block;     /* where the codes of the last of them started */
    cx_u32 check;       /* the Adler-32 or CRC-32 of the output so far */
    cx_u32 members;     /* gzip members finished */
} inflater;

_Static_assert(1024 + 288 * 32 / 6 <= LT_SIZE, "a small table fits too");
_Static_assert(sizeof(inflater) <= CX_INFLATE_CTX, "the context fits what std.zlib makes room for");

void cx_inflate_start(cx_u8* ctx, cx_u32 format, cx_usize start) {
    once(&tables_ready, tables_init);
    inflater* z = (inflater*)ctx;
    z->bits = 0, z->nbits = 0, z->overrun = 0, z->at = 0;
    z->start = z->len = z->checked = start;
    z->stored = 0;
    z->format = format, z->stage = S_HEADER, z->last = 0, z->fixed = 0;
    z->check = format == F_ZLIB ? 1 : 0;
    z->members = 0, z->blocks = 0, z->block = 0;
}

cx_usize cx_inflate_len(const cx_u8* ctx) { return ((const inflater*)ctx)->len; }
cx_usize cx_inflate_used(const cx_u8* ctx) { return ((const inflater*)ctx)->at; }

/* A gzip member's header at in[*at]: 0 if it is one, and *at moves past it; -1 if it isn't one;
 * -2 if the input ends inside it. The reserved flags are ignored and the header's own CRC is
 * checked, as Java does. */
static int gzip_header(const cx_u8* in, cx_usize n, cx_usize* at) {
    cx_usize p = *at;
    if (n - p >= 1 && in[p] != 0x1f) return -1;
    if (n - p >= 2 && in[p + 1] != 0x8b) return -1;
    if (n - p >= 3 && in[p + 2] != 8) return -1;
    if (n - p < 10) return -2;
    cx_u32 flags = in[p + 3];
    p += 10;
    if (flags & 4) {
        if (n - p < 2) return -2;
        cx_usize x = (cx_usize)in[p] | (cx_usize)in[p + 1] << 8;
        p += 2;
        if (n - p < x) return -2;
        p += x;
    }
    for (cx_u32 f = 8; f <= 16; f <<= 1)
        if (flags & f) {
            const cx_u8* z = memchr(in + p, 0, n - p);
            if (!z) return -2;
            p = (cx_usize)(z - in) + 1;
        }
    if (flags & 2) {
        if (n - p < 2) return -2;
        cx_u32 c = cx_zlib_crc32(0, in + *at, p - *at);
        if ((cx_u32)in[p] != (c & 0xff) || (cx_u32)in[p + 1] != (c >> 8 & 0xff)) return -1;
        p += 2;
    }
    *at = p;
    return 0;
}

/* Copies a match of `len` bytes from `dist` back. It may write up to 31 bytes past the end, which
 * the fast loop leaves room for, and which later output writes over. */
static inline void copy_match(cx_u8* op, cx_u32 dist, cx_u32 len) {
    const cx_u8* src = op - dist;
    cx_u8* end = op + len;
    if (dist >= 16) {
        do {
            memcpy(op, src, 16);
            memcpy(op + 16, src + 16, 16);
            op += 32, src += 32;
        } while (op < end);
    } else if (dist >= 8) {
        do {
            store64(op, load64(src));
            op += 8, src += 8;
        } while (op < end);
    } else if (dist == 1) {
        cx_u64 v = 0x0101010101010101ull * src[0];
        do {
            store64(op, v);
            op += 8;
        } while (op < end);
    } else {
        /* The first 8 bytes one at a time; after that the pattern repeats every multiple of
         * `dist` that's 8 or more, so 8 bytes at a time can be copied from that far back. */
        for (int i = 0; i < 8; i++) op[i] = src[i];
        static const cx_u8 period[8] = {0, 0, 8, 9, 8, 10, 12, 14};
        cx_u32 p = period[dist];
        for (cx_u32 i = 8; i < len; i += 8) store64(op + i, load64(op + i - p));
    }
}

#define REFILL()                                                                \
    do {                                                                        \
        if (n - at >= 8) {                                                      \
            bits |= load64(in + at) << nbits;                                   \
            at += (63 - nbits) >> 3;                                            \
            nbits |= 56;                                                        \
        } else {                                                                \
            while (nbits <= 56) {                                               \
                if (at < n) bits |= (cx_u64)in[at++] << nbits;                  \
                else overrun++;                                                 \
                nbits += 8;                                                     \
            }                                                                   \
        }                                                                       \
    } while (0)
#define DROP(k) (bits >>= (k), nbits -= (k))
/* Whether some of the bits used were the zeros past the end of the input. */
#define PAST_END() (overrun * 8 > nbits)
#define FAIL(code) \
    do {           \
        st = code; \
        goto leave; \
    } while (0)

/* What the fast loop starts from and leaves. */
typedef struct {
    const cx_u8* ip;
    cx_u8* op;
    cx_u64 bits, have; /* only the low 6 bits of `have` count */
} fast_state;

#define FILL()                             \
    do {                                   \
        bits |= load64(ip) << (have & 63); \
        ip += (~have & 63) >> 3;           \
        have |= 56;                        \
    } while (0)
#define TAKE(e) (bits >>= TAKES(e), have -= (e))
/* The first turn reads up to 15 bytes past where it starts. A turn writes at most a match of 258
 * and 31 bytes more. */
#define FAST_IN 16
#define FAST_OUT 289
/* How much output there must be for a literal's bytes, taken for a distance, not to reach before it. */
#define FAR_IN (1u << 17)

/* Writes what an entry with F_STEP makes, `v` being the bits from it on. The literals are written
 * as if there were always two, and then a copy after them, which for literals is of anything, and
 * for a match is all of it. What's past the entry's own bytes is written over later. */
static inline cx_u8* step_out(cx_u8* op, entry e, cx_u64 v) {
    cx_u8 lane[32];
    cx_u8* to = op + LITERALS(e);
    memcpy(lane, to - VALUE(e, v), 32);
    op[0] = (cx_u8)(e >> 16);
    op[1] = (cx_u8)(e >> 24);
    memcpy(to, lane, 32);
    return op + MAKES(e);
}

/* Inflates while there's this much input and room, so no check is needed until the next turn: 0
 * when there's less, 1 at the end of the block, and -1 for what zlib rejects. `deep` is whether
 * there's FAR_IN of output already. `e` is always the entry of the next bits, looked up before
 * the last one's output is written. */
static inline __attribute__((always_inline)) int fast(fast_state* s, const cx_u8* ilast, cx_u8* olast, const cx_u8* ostart, const entry* lt, const entry* dt, cx_u32 root, cx_bool deep) {
    const cx_u8* ip = s->ip;
    cx_u8* op = s->op;
    cx_u64 bits = s->bits, have = s->have, v;
    const cx_u64 mask = ((cx_u64)1 << root) - 1;
    int end = 0;
    FILL();
    entry e = lt[bits & mask];
    do {
        if (deep) {
            if (e & F_STEP) {
                entry f = e;
                v = bits;
                TAKE(f);
                e = lt[bits & mask];
                op = step_out(op, f, v);
                if (e & F_STEP) {
                    f = e;
                    v = bits;
                    TAKE(f);
                    e = lt[bits & mask];
                    op = step_out(op, f, v);
                }
                FILL();
                continue;
            }
        } else if (e & F_LIT) {
            /* Three of these take 33 bits at most, so a fourth can be looked up. */
            for (int i = 0; i < 3 && (e & F_LIT); i++) {
                op[0] = (cx_u8)(e >> 16);
                op[1] = (cx_u8)(e >> 24);
                op += LITERALS(e);
                TAKE(e);
                e = lt[bits & mask];
            }
            FILL();
            continue;
        } else if (e & F_STEP) {
            cx_u32 dist = VALUE(e, bits), len = MAKES(e);
            if (dist > (cx_usize)(op - ostart)) {
                end = -1;
                break;
            }
            TAKE(e);
            FILL();
            e = lt[bits & mask];
            memcpy(op, op - dist, 16);
            memcpy(op + 16, op + 16 - dist, 16);
            op += len;
            continue;
        }
        if (e & (F_SUB | F_EOB | F_BAD)) {
            if (e & F_SUB) e = SECOND(lt, e, bits, root);
            if (e & F_LIT) {
                *op++ = (cx_u8)(e >> 16);
                TAKE(e);
                FILL();
                e = lt[bits & mask];
                continue;
            }
            if (e & (F_EOB | F_BAD)) {
                TAKE(e);
                end = e & F_BAD ? -1 : 1;
                break;
            }
        }
        cx_u32 len = VALUE(e, bits);
        TAKE(e);
        entry d = dt[LOW(bits, DBITS)];
        if (d & (F_SUB | F_BAD)) {
            if (d & F_SUB) d = SECOND(dt, d, bits, DBITS);
            if (d & F_BAD) {
                end = -1;
                break;
            }
        }
        cx_u32 dist = VALUE(d, bits);
        TAKE(d);
        if (!deep && dist > (cx_usize)(op - ostart)) {
            end = -1;
            break;
        }
        /* A length and a distance take 48 bits at most, so 8 are left. */
        FILL();
        e = lt[bits & mask];
        copy_match(op, dist, len);
        op += len;
    } while (ip <= ilast && op <= olast);
    s->ip = ip, s->op = op, s->bits = bits, s->have = have & 63;
    return end;
}

static __attribute__((noinline)) int fast_near(fast_state* s, const cx_u8* ilast, cx_u8* olast, const cx_u8* ostart, const entry* lt, const entry* dt, cx_u32 root) {
    return fast(s, ilast, olast, ostart, lt, dt, root, 0);
}

static __attribute__((noinline)) int fast_deep(fast_state* s, const cx_u8* ilast, cx_u8* olast, const cx_u8* ostart, const entry* lt, const entry* dt, cx_u32 root) {
    return fast(s, ilast, olast, ostart, lt, dt, root, 1);
}

/* Brings the checksum up to `to` in the output. */
static void check_to(inflater* z, const cx_u8* out, cx_usize to) {
    cx_usize from = z->checked;
    if (z->format != F_RAW) z->check = z->format == F_GZIP ? cx_zlib_crc32(z->check, out + from, to - from) : cx_zlib_adler32(z->check, out + from, to - from);
    z->checked = to;
}

/* Gives back the whole bytes left in `bits`, after dropping what's left of the current byte, so
 * the input can be read a byte at a time from `at`. */
#define UNREAD()                          \
    do {                                  \
        DROP(nbits & 7);                  \
        if (PAST_END()) FAIL(-2);         \
        at -= (nbits >> 3) - overrun;     \
        bits = 0, nbits = 0, overrun = 0; \
    } while (0)

/* Inflates from in[0..n), the same bytes on every call, into out[len..end), where `out` is the
 * list's memory, which may have moved since the last call. Returns 0 when the stream has ended,
 * 1 when it needs more room, 2 when it stopped at `end` because `final` says there's no more
 * room, and -1 for a stream zlib rejects, -2 for one that's cut off, -3 for a wrong checksum,
 * -4 for one that needs a preset dictionary.
 * After 1 the next call carries on; after anything else, there's no next call. */
cx_i32 cx_inflate(cx_u8* ctx, const cx_u8* in, cx_usize n, cx_u8* out, cx_usize end, cx_bool final) {
    inflater* z = (inflater*)ctx;
    cx_u64 bits = z->bits;
    cx_u32 nbits = z->nbits, overrun = z->overrun;
    cx_usize at = z->at;
    cx_u8 *op = out + z->len, *oend = out + end;
    const cx_u8* ostart = out + z->start;
    cx_i32 st = 0;
    for (;;) switch (z->stage) {
            case S_HEADER:
                if (z->format == F_ZLIB) {
                    if (n - at < 2) FAIL(-2);
                    cx_u32 cmf = in[at], flg = in[at + 1];
                    if ((cmf << 8 | flg) % 31 || (cmf & 15) != 8 || cmf >> 4 > 7) FAIL(-1);
                    /* A preset dictionary: zlib reads its id, then waits to be given it. */
                    if (flg & 0x20) {
                        if (n - at < 6) FAIL(-2);
                        at += 6;
                        FAIL(-4);
                    }
                    at += 2;
                } else if (z->format == F_GZIP) {
                    int h = gzip_header(in, n, &at);
                    if (h) FAIL(h);
                }
                z->stage = S_BLOCK;
                break;
            case S_BLOCK: {
                REFILL();
                z->last = (cx_u32)bits & 1;
                cx_u32 type = (cx_u32)bits >> 1 & 3;
                DROP(3);
                if (PAST_END()) FAIL(-2);
                if (type == 0) {
                    DROP(nbits & 7);
                    REFILL();
                    cx_u32 len = (cx_u32)bits & 0xffff, nlen = (cx_u32)(bits >> 16) & 0xffff;
                    DROP(32);
                    if (PAST_END()) FAIL(-2);
                    if (len != (~nlen & 0xffff)) FAIL(-1);
                    UNREAD();
                    z->stored = len;
                    z->stage = S_STORED;
                } else if (type == 1) {
                    z->fixed = 1;
                    z->stage = S_CODES;
                } else if (type == 2) {
                    cx_u32 nlen = ((cx_u32)bits & 31) + 257, ndist = ((cx_u32)bits >> 5 & 31) + 1, ncode = ((cx_u32)bits >> 10 & 15) + 4;
                    DROP(14);
                    if (PAST_END()) FAIL(-2);
                    if (nlen > 286 || ndist > 30) FAIL(-1);
                    cx_u8 cl[19] = {0};
                    for (cx_u32 i = 0; i < ncode; i++) {
                        if (nbits < 3) REFILL();
                        cl[cl_order[i]] = (cx_u8)(bits & 7);
                        DROP(3);
                    }
                    if (PAST_END()) FAIL(-2);
                    entry ct[128];
                    cx_u16 pattern[288], dpattern[32];
                    if (!build(ct, 7, cl, 19, K_CODES, pattern)) FAIL(-1);
                    cx_u8 lens[316];
                    cx_u32 i = 0, total = nlen + ndist;
                    while (i < total) {
                        if (nbits < 14) REFILL();
                        cx_u32 e = (cx_u32)ct[bits & 127];
                        DROP(TAKES(e));
                        cx_u32 sym = e >> 16, rep;
                        cx_u8 v = 0;
                        if (sym < 16) {
                            if (PAST_END()) FAIL(-2);
                            lens[i++] = (cx_u8)sym;
                            continue;
                        }
                        if (sym == 16) {
                            rep = 3 + ((cx_u32)bits & 3);
                            DROP(2);
                        } else if (sym == 17) {
                            rep = 3 + ((cx_u32)bits & 7);
                            DROP(3);
                        } else {
                            rep = 11 + ((cx_u32)bits & 127);
                            DROP(7);
                        }
                        if (PAST_END()) FAIL(-2);
                        if (sym == 16) {
                            if (i == 0) FAIL(-1);
                            v = lens[i - 1];
                        }
                        if (rep > total - i) FAIL(-1);
                        memset(lens + i, v, rep);
                        i += rep;
                    }
                    if (lens[256] == 0) FAIL(-1);
                    /* After a short block the next is likely short too, and the large table wouldn't pay. */
                    z->root = n - at < SMALL_IN || (z->blocks++ && at - z->block < SHORT_BLOCK) ? LBITS_SMALL : LBITS;
                    z->block = at;
                    if (!build(z->lt, (int)z->root, lens, (int)nlen, K_LENS, pattern) || !build(z->dt, DBITS, lens + nlen, (int)ndist, K_DISTS, dpattern)) FAIL(-1);
                    if (z->root == LBITS) join(z->lt, lens, pattern, (int)nlen, z->dt);
                    z->fixed = 0;
                    z->stage = S_CODES;
                } else {
                    FAIL(-1);
                }
                break;
            }
            case S_STORED: {
                if (z->stored == 0) {
                    z->stage = z->last ? S_TRAILER : S_BLOCK;
                    break;
                }
                cx_usize k = z->stored, room = (cx_usize)(oend - op);
                if (k > n - at) k = n - at;
                if (k > room) k = room;
                memcpy(op, in + at, k);
                op += k, at += k, z->stored -= k;
                if (z->stored == 0) break;
                if (op == oend) FAIL(final ? 2 : 1);
                FAIL(-2);
            }
            case S_CODES: {
                const entry* lt = z->fixed ? fixed_lt : z->lt;
                const entry* dt = z->fixed ? fixed_dt : z->dt;
                const cx_u32 root = z->fixed ? LBITS : z->root;
                const cx_u64 mask = ((cx_u64)1 << root) - 1;
                for (;;) {
                    if (n - at >= FAST_IN && (cx_usize)(oend - op) >= FAST_OUT) {
                        fast_state s = {in + at, op, bits, nbits};
                        const cx_u8* ilast = in + n - FAST_IN;
                        cx_u8* olast = oend - FAST_OUT;
                        int end = 0;
                        if ((cx_usize)(op - ostart) < FAR_IN) {
                            cx_u8* turn = (cx_usize)(olast - ostart) < FAR_IN ? olast : (cx_u8*)ostart + FAR_IN;
                            end = fast_near(&s, ilast, turn, ostart, lt, dt, root);
                        }
                        if (!end && s.ip <= ilast && s.op <= olast) end = fast_deep(&s, ilast, olast, ostart, lt, dt, root);
                        at = (cx_usize)(s.ip - in), op = s.op, bits = s.bits, nbits = (cx_u32)s.have;
                        if (end < 0) FAIL(-1);
                        if (end) goto block_end;
                    }
                    /* Slow: one symbol, checking everything, and putting the bits back if the
                     * symbol's output doesn't fit and more room is coming. */
                    cx_u64 sbits = bits;
                    cx_u32 snbits = nbits, sover = overrun;
                    cx_usize sat = at;
                    REFILL();
                    entry e = lt[bits & mask];
                    if (e & F_SUB) e = SECOND(lt, e, bits, root);
                    /* Of two literals, only the first. */
                    cx_u64 v = bits;
                    DROP(e & F_LIT ? CODE_BITS(e) : TAKES(e));
                    if (PAST_END()) FAIL(-2);
                    if (e & F_LIT) {
                        if (op == oend) {
                            bits = sbits, nbits = snbits, overrun = sover, at = sat;
                            FAIL(final ? 2 : 1);
                        }
                        *op++ = (cx_u8)(e >> 16);
                        continue;
                    }
                    if (e & F_EOB) goto block_end;
                    if (e & F_BAD) FAIL(-1);
                    cx_u32 len = MAKES(e), dist = VALUE(e, v);
                    if (!(e & F_STEP)) {
                        len = dist;
                        entry d = dt[LOW(bits, DBITS)];
                        if (d & F_SUB) d = SECOND(dt, d, bits, DBITS);
                        v = bits;
                        DROP(TAKES(d));
                        if (PAST_END()) FAIL(-2);
                        if (d & F_BAD) FAIL(-1);
                        dist = VALUE(d, v);
                    }
                    cx_usize room = (cx_usize)(oend - op);
                    /* zlib checks the distance only when it has room to copy. */
                    if (room == 0) {
                        bits = sbits, nbits = snbits, overrun = sover, at = sat;
                        FAIL(final ? 2 : 1);
                    }
                    if (dist > (cx_usize)(op - ostart)) FAIL(-1);
                    if (len > room) {
                        if (!final) {
                            bits = sbits, nbits = snbits, overrun = sover, at = sat;
                            FAIL(1);
                        }
                        const cx_u8* src = op - dist;
                        for (cx_usize i = 0; i < room; i++) op[i] = src[i];
                        op = oend;
                        FAIL(2);
                    }
                    const cx_u8* src = op - dist;
                    for (cx_u32 i = 0; i < len; i++) op[i] = src[i];
                    op += len;
                }
            block_end:
                z->stage = z->last ? S_TRAILER : S_BLOCK;
                break;
            }
            case S_TRAILER: {
                UNREAD();
                cx_usize to = (cx_usize)(op - out);
                check_to(z, out, to);
                if (z->format == F_ZLIB) {
                    if (n - at < 4) FAIL(-2);
                    cx_u32 want = (cx_u32)in[at] << 24 | (cx_u32)in[at + 1] << 16 | (cx_u32)in[at + 2] << 8 | in[at + 3];
                    if (want != z->check) FAIL(-3);
                    at += 4;
                } else if (z->format == F_GZIP) {
                    if (n - at < 8) FAIL(-2);
                    if (load32(in + at) != z->check || load32(in + at + 4) != (cx_u32)(to - z->start)) FAIL(-3);
                    at += 8;
                    /* Another member may follow, as Java reads on into one. Anything else after
                     * the first member is ignored, as Java ignores it. */
                    cx_usize next = at;
                    if (n - at > 0 && gzip_header(in, n, &next) == 0) {
                        at = next;
                        z->members++;
                        z->start = to;
                        z->check = 0;
                        ostart = out + to;
                        z->stage = S_BLOCK;
                        break;
                    }
                }
                z->stage = S_DONE;
                break;
            }
            default:
                st = 0;
                goto leave;
        }
leave:
    if (z->stage != S_DONE) check_to(z, out, (cx_usize)(op - out));
    z->bits = bits, z->nbits = nbits, z->overrun = overrun, z->at = at;
    z->len = (cx_usize)(op - out);
    return st;
}

/* --- deflating ------------------------------------------------------------------------------ */

#define WSIZE 32768u
#define MIN_MATCH 4
#define MAX_MATCH 258
#define BLOCK_SYMS 16384

/* How hard each level looks: how many earlier positions it tries and the length that's good
 * enough to stop at. From LAZY_FROM on, it looks at the next position before taking a match. */
typedef struct {
    cx_u16 chain, nice, max_lazy;
} level_cfg;
static const level_cfg levels[10] = {
    {0, 0, 0}, {2, 16, 0}, {6, 32, 0}, {16, 64, 0}, {4, 12, 8},
    {8, 24, 12}, {12, 48, 12}, {35, 130, 32}, {150, 258, 64}, {300, 258, 258},
};
#define LAZY_FROM 4

/* The table of three-byte matches: its size, and how far back such a match may be, past which its
 * distance costs more than it saves, as libdeflate counts it. */
#define H3BITS 14
#define FAR3 8192

/* A block may end once this many symbols are counted since it last looked, and is at least
 * MIN_BLOCK bytes, with as many to come. */
#define SPLIT_EVERY 512
#define MIN_BLOCK 5000

typedef struct {
    cx_u8* p;
    cx_u64 bits;
    cx_u32 n;
} bitout;

/* Adds `k` bits, k at most 32. A full 32 go out as one 8-byte store, which the output leaves
 * room for. */
static inline void put(bitout* w, cx_u64 v, cx_u32 k) {
    w->bits |= v << w->n;
    w->n += k;
    if (w->n >= 32) {
        store64(w->p, w->bits);
        w->p += 4;
        w->bits >>= 32;
        w->n -= 32;
    }
}

/* Writes out the whole bytes, after padding to a byte. */
static void put_align(bitout* w) {
    w->n = (w->n + 7) & ~7u;
    while (w->n) {
        *w->p++ = (cx_u8)w->bits;
        w->bits >>= 8;
        w->n -= 8;
    }
}

typedef struct {
    const cx_u8* in;
    cx_u32 n;
    cx_u32* head;
    cx_u32* prev;
    cx_u32* head3;    /* the lazy levels' last position with each three bytes' hash */
    cx_u32 hbits, h3bits, wmask, base;
    cx_u32* syms;     /* a literal's byte, or 1 << 24 | distance << 8 | (length - 3) */
    cx_u32 nsyms;
    cx_u32 block;     /* the first input byte of the current block */
    cx_u32 rep;       /* the last match's distance, or 0 */
    cx_u32 lfreq[286], dfreq[30];
    bitout w;
    /* The lazy levels' symbols by kind, the block's until it last looked and those since: a
     * literal's top two bits and lowest, and a match short or long (block_should_end). */
    cx_u32 kinds[10], new_kinds[10], nkinds, new_nkinds;
} deflater;

static inline cx_u32 hash4(const cx_u8* p, cx_u32 bits) { return (load32(p) * 0x9E3779B1u) >> (32 - bits); }
static inline cx_u32 hash3(const cx_u8* p, cx_u32 bits) { return ((load32(p) << 8) * 0x9E3779B1u) >> (32 - bits); }

static inline cx_u32 match_len(const cx_u8* a, const cx_u8* b, cx_u32 max) {
    cx_u32 len = 0;
    while (len + 8 <= max) {
        cx_u64 x = load64(a + len) ^ load64(b + len);
        if (x) return len + (cx_u32)(__builtin_ctzll(x) >> 3);
        len += 8;
    }
    while (len < max && a[len] == b[len]) len++;
    return len;
}

/* The longest match for the position at `pos` longer than `best`, trying up to `chain` earlier
 * positions from `raw_cand` (epoch-offset by `D->base`) back. Sets *dist when it finds one. */
static inline cx_u32 longest(const deflater* D, cx_u32 pos, cx_u32 raw_cand, cx_u32 best, cx_u32* dist, cx_u32 chain, cx_u32 nice) {
    const cx_u8* in = D->in;
    const cx_u8* cur = in + pos;
    cx_u32 max = D->n - pos < MAX_MATCH ? D->n - pos : MAX_MATCH;
    if (nice > max) nice = max;
    if (best >= max) return best;
    const cx_u32* prev = D->prev;
    cx_u32 wmask = D->wmask;
    cx_u32 base = D->base;
    cx_u32 cur0 = load32(cur);
    cx_u32 min_raw = pos > WSIZE ? base + (pos - WSIZE) : base;
    if (best == MIN_MATCH - 1) {
        /* Initial search for the first >= 4-byte match: avoid redundant second load32(m). */
        while (raw_cand >= min_raw && chain--) {
            cx_u32 cand = raw_cand - base;
            const cx_u8* m = in + cand;
            if (load32(m) == cur0) {
                cx_u32 len = match_len(m, cur, max);
                best = len;
                *dist = pos - cand;
                if (len >= nice) return best;
                cx_u32 next = prev[cand & wmask];
                if (next >= raw_cand) return best;
                raw_cand = next;
                goto have_match;
            }
            cx_u32 next = prev[cand & wmask];
            if (next >= raw_cand) return best;
            raw_cand = next;
        }
        return best;
    }
have_match:;
    cx_u32 cur_end = load32(cur + best - 3);
    while (raw_cand >= min_raw && chain--) {
        cx_u32 cand = raw_cand - base;
        const cx_u8* m = in + cand;
        /* The byte at `best` has to match for the match to be longer, and the first four for it
         * to be one at all: both are checked with one load before comparing the rest. */
        if (load32(m + best - 3) == cur_end && load32(m) == cur0) {
            cx_u32 len = match_len(m, cur, max);
            if (len > best) {
                best = len;
                *dist = pos - cand;
                if (len >= nice) break;
                cur_end = load32(cur + best - 3);
            }
        }
        cx_u32 next = prev[cand & wmask];
        if (next >= raw_cand) break;
        raw_cand = next;
    }
    return best;
}

/* The lazy levels' match at the last match's distance. Rows of an image and records of a table
 * repeat at one distance, and the chain may not reach it when it's full of commoner strings, as a
 * dithered image's chains are: there it makes the stream a third shorter. It's tried wherever the
 * chain is searched, stands in for the search when it's as long as `nice`, and wins only by being
 * longer, since on a tie the chain's match is the nearer. On chunk data it costs about 2.5% of
 * level 6's time, and the bytes come out within 0.02% of what they were. */
static inline cx_u32 rep_match(const deflater* D, cx_u32 pos) {
    const cx_u8* cur = D->in + pos;
    cx_u32 rep = D->rep, max = D->n - pos < MAX_MATCH ? D->n - pos : MAX_MATCH;
    /* rep is 0 or past the start only before the first match. Otherwise the first 8 bytes say
     * how long it is without a branch that depends on the data, which in most data seldom
     * repeats at one distance for long. */
    if (rep - 1 >= pos || max < 8) return rep - 1 >= pos ? 0 : match_len(cur - rep, cur, max);
    cx_u64 x = load64(cur - rep) ^ load64(cur);
    if (x) return (cx_u32)(__builtin_ctzll(x) >> 3);
    return match_len(cur - rep, cur, max);
}

static inline void insert(deflater* D, cx_u32 pos) {
    cx_u32 h = hash4(D->in + pos, D->hbits);
    D->prev[pos & D->wmask] = D->head[h];
    D->head[h] = pos + D->base;
}

/* `insert`, and into the table of three-byte matches, for the lazy levels. */
static inline void insert_both(deflater* D, cx_u32 pos) {
    D->head3[hash3(D->in + pos, D->h3bits)] = pos + D->base;
    insert(D, pos);
}

/* Huffman code lengths of at most `limit` bits for the symbols with these frequencies; 0 for a
 * symbol that isn't used. The code is made with two queues: the leaves sorted by frequency, and
 * the inner nodes in the order they're made, which is sorted too. If it comes out too deep, codes
 * past the limit are moved up and others moved down until the lengths fit again. Then the lengths
 * go to the leaves in order, the longest to the rarest. At least two symbols get codes, so the
 * code is complete. */
static void code_lengths(const cx_u32* freq, int n, int limit, cx_u8* lens) {
    cx_u32 buf_a[288], buf_b[288];
    int m = 0;
    for (int s = 0; s < n; s++) {
        lens[s] = 0;
        if (freq[s]) buf_a[m++] = freq[s] << 9 | (cx_u32)s;
    }
    if (m < 2) {
        /* One symbol or none: give two a one-bit code. */
        int a = m ? (int)(buf_a[0] & 511) : 0;
        lens[a] = 1;
        lens[a == 0 ? 1 : 0] = 1;
        return;
    }
    /* Sort by frequency, then symbol: bottom-up merge sort ping-ponging buffers without memcpy. */
    cx_u32* src = buf_a;
    cx_u32* dst = buf_b;
    for (int width = 1; width < m; width *= 2) {
        for (int lo = 0; lo < m; lo += 2 * width) {
            int mid = lo + width < m ? lo + width : m, hi = lo + 2 * width < m ? lo + 2 * width : m;
            int i = lo, j = mid, k = lo;
            while (i < mid && j < hi) dst[k++] = src[i] <= src[j] ? src[i++] : src[j++];
            while (i < mid) dst[k++] = src[i++];
            while (j < hi) dst[k++] = src[j++];
        }
        cx_u32* sw = src;
        src = dst;
        dst = sw;
    }
    cx_u32* leaf = src;
    /* Nodes 0..m-1 are the leaves, m..2m-2 the inner nodes. */
    cx_u32 weight[576];
    cx_u16 parent[576];
    for (int i = 0; i < m; i++) weight[i] = leaf[i] >> 9;
    int li = 0, ni = m;
    for (int k = m; k < 2 * m - 1; k++) {
        int pick[2];
        for (int t = 0; t < 2; t++) pick[t] = li < m && (ni >= k || weight[li] <= weight[ni]) ? li++ : ni++;
        weight[k] = weight[pick[0]] + weight[pick[1]];
        parent[pick[0]] = parent[pick[1]] = (cx_u16)k;
    }
    cx_u8 depth[576];
    depth[2 * m - 2] = 0;
    cx_u32 count[32] = {0};
    for (int k = 2 * m - 3; k >= 0; k--) {
        depth[k] = depth[parent[k]] + 1;
        if (k < m) count[depth[k] < 31 ? depth[k] : 31]++;
    }
    int max = 31;
    while (count[max] == 0) max--;
    if (max > limit) {
        for (int len = limit + 1; len < 32; len++) count[limit] += count[len], count[len] = 0;
        cx_u32 total = 0;
        for (int len = 1; len <= limit; len++) total += count[len] << (limit - len);
        while (total > 1u << limit) {
            /* A leaf at the limit becomes the sibling of a shorter leaf moved down one: one less
             * unit of the limit's length in all. */
            count[limit]--;
            int len = limit - 1;
            while (count[len] == 0) len--;
            count[len]--;
            count[len + 1] += 2;
            total--;
        }
    }
    int i = 0;
    for (int len = limit; len >= 1; len--)
        for (cx_u32 c = 0; c < count[len]; c++) lens[leaf[i++] & 511] = (cx_u8)len;
}

/* The canonical codes for these lengths, reversed to go out first bit first. */
static void make_codes(const cx_u8* lens, int n, cx_u16* codes) {
    cx_u16 count[16] = {0}, next[16];
    for (int s = 0; s < n; s++) count[lens[s]]++;
    count[0] = 0;
    cx_u32 c = 0;
    for (int len = 1; len < 16; len++) {
        c = (c + count[len - 1]) << 1;
        next[len] = (cx_u16)c;
    }
    for (int s = 0; s < n; s++)
        if (lens[s]) codes[s] = (cx_u16)reverse(next[lens[s]]++, lens[s]);
}

/* The code length code's symbols for the lengths, run-length coded: 16 repeats the last length
 * 3 to 6 times, 17 gives 3 to 10 zeros and 18 gives 11 to 138. Each is the symbol, with the
 * repeat's extra bits above bit 5. Returns how many. */
static int rle_lengths(const cx_u8* lens, int n, cx_u16* out) {
    int k = 0;
    for (int i = 0; i < n;) {
        cx_u8 v = lens[i];
        int run = 1;
        while (i + run < n && lens[i + run] == v) run++;
        i += run;
        if (v == 0) {
            while (run >= 11) {
                int r = run < 138 ? run : 138;
                out[k++] = (cx_u16)(18 | (r - 11) << 5);
                run -= r;
            }
            if (run >= 3) {
                out[k++] = (cx_u16)(17 | (run - 3) << 5);
                run = 0;
            }
        } else {
            out[k++] = v;
            run--;
            while (run >= 3) {
                int r = run < 6 ? run : 6;
                out[k++] = (cx_u16)(16 | (r - 3) << 5);
                run -= r;
            }
        }
        while (run-- > 0) out[k++] = v;
    }
    return k;
}

static void put_stored(deflater* D, cx_u32 from, cx_u32 to, int last) {
    do {
        cx_u32 len = to - from < 65535 ? to - from : 65535;
        int end = from + len == to;
        put(&D->w, (cx_u64)(last && end), 3);
        put_align(&D->w);
        cx_u8* p = D->w.p;
        p[0] = (cx_u8)len, p[1] = (cx_u8)(len >> 8), p[2] = (cx_u8)~len, p[3] = (cx_u8)(~len >> 8);
        memcpy(p + 4, D->in + from, len);
        D->w.p = p + 4 + len;
        from += len;
    } while (from < to);
}

static void put_symbols(deflater* D, const cx_u16* lcode, const cx_u8* llen, const cx_u16* dcode, const cx_u8* dlen) {
    cx_u8* wp = D->w.p;
    cx_u64 bits = D->w.bits;
    cx_u32 bn = D->w.n;
    store64(wp, bits);
    wp += bn >> 3;
    bits >>= bn & ~7u;
    bn &= 7u;
    const cx_u32* syms = D->syms;
    cx_u32 nsyms = D->nsyms;
    for (cx_u32 i = 0; i < nsyms; i++) {
        cx_u32 s = syms[i];
        if (s < 256) {
            bits |= (cx_u64)lcode[s] << bn;
            bn += llen[s];
            if (bn >= 48) {
                store64(wp, bits);
                wp += bn >> 3;
                bits >>= bn & ~7u;
                bn &= 7u;
            }
            continue;
        }
        if (bn > 15) {
            store64(wp, bits);
            wp += bn >> 3;
            bits >>= bn & ~7u;
            bn &= 7u;
        }
        cx_u32 l3 = s & 255, dist = s >> 8 & 0xffff;
        cx_u32 lc = len_code[l3], ls = 257 + lc;
        bits |= (lcode[ls] | (cx_u64)(l3 + 3 - len_base[lc]) << llen[ls]) << bn;
        bn += llen[ls] + len_extra[lc];
        cx_u32 dc = dist_code(dist);
        bits |= (dcode[dc] | (cx_u64)(dist - dist_base[dc]) << dlen[dc]) << bn;
        bn += dlen[dc] + dist_extra[dc];
        store64(wp, bits);
        wp += bn >> 3;
        bits >>= bn & ~7u;
        bn &= 7u;
    }
    if (bn > 48) {
        store64(wp, bits);
        wp += bn >> 3;
        bits >>= bn & ~7u;
        bn &= 7u;
    }
    bits |= (cx_u64)lcode[256] << bn;
    bn += llen[256];
    store64(wp, bits);
    wp += bn >> 3;
    bits >>= bn & ~7u;
    bn &= 7u;
    D->w.p = wp;
    D->w.bits = bits;
    D->w.n = bn;
}

/* Writes the symbols so far as one block covering in[D->block..to), in whichever of the three
 * kinds is shortest, and starts the next. */
static void flush_block(deflater* D, cx_u32 to, int last) {
    D->lfreq[256] = 1;
    cx_u8 llen[286], dlen[30], cllen[19];
    cx_u16 lcode[286], dcode[30], clcode[19];
    code_lengths(D->lfreq, 286, 15, llen);
    code_lengths(D->dfreq, 30, 15, dlen);
    int nl = 286, nd = 30;
    while (nl > 257 && llen[nl - 1] == 0) nl--;
    while (nd > 1 && dlen[nd - 1] == 0) nd--;
    cx_u8 all[316];
    memcpy(all, llen, (size_t)nl);
    memcpy(all + nl, dlen, (size_t)nd);
    cx_u16 rle[316];
    int nrle = rle_lengths(all, nl + nd, rle);
    cx_u32 clfreq[19] = {0};
    for (int i = 0; i < nrle; i++) clfreq[rle[i] & 31]++;
    code_lengths(clfreq, 19, 7, cllen);
    int ncl = 19;
    while (ncl > 4 && cllen[cl_order[ncl - 1]] == 0) ncl--;

    /* The cost of each kind, in bits. */
    cx_u64 extra = 0, dyn = 3 + 14 + 3 * (cx_u64)ncl, fix = 3;
    for (int s = 0; s < 19; s++) dyn += (cx_u64)clfreq[s] * cllen[s];
    dyn += 2 * (cx_u64)clfreq[16] + 3 * (cx_u64)clfreq[17] + 7 * (cx_u64)clfreq[18];
    for (int s = 0; s < 286; s++) {
        dyn += (cx_u64)D->lfreq[s] * llen[s];
        fix += (cx_u64)D->lfreq[s] * fixed_llen[s];
        if (s >= 257) extra += (cx_u64)D->lfreq[s] * len_extra[s - 257];
    }
    for (int s = 0; s < 30; s++) {
        dyn += (cx_u64)D->dfreq[s] * dlen[s];
        fix += (cx_u64)D->dfreq[s] * 5;
        extra += (cx_u64)D->dfreq[s] * dist_extra[s];
    }
    dyn += extra, fix += extra;
    cx_u32 bytes = to - D->block;
    cx_u64 pieces = bytes / 65535 + (bytes % 65535 != 0 || bytes == 0);
    /* Padding to a byte is up to 7 bits; counting it all keeps stored from winning a tie it
     * might lose. */
    cx_u64 stored = (cx_u64)bytes * 8 + pieces * (3 + 7 + 32);

    if (stored <= dyn && stored <= fix) {
        put_stored(D, D->block, to, last);
    } else if (fix <= dyn) {
        put(&D->w, (cx_u64)(2 | last), 3);
        put_symbols(D, fixed_lcode, fixed_llen, fixed_dcode, fixed_dlen);
    } else {
        put(&D->w, (cx_u64)(4 | last), 3);
        make_codes(llen, 286, lcode);
        make_codes(dlen, 30, dcode);
        make_codes(cllen, 19, clcode);
        put(&D->w, (cx_u64)(nl - 257) | (cx_u64)(nd - 1) << 5 | (cx_u64)(ncl - 4) << 10, 14);
        for (int i = 0; i < ncl; i++) put(&D->w, cllen[cl_order[i]], 3);
        static const cx_u8 rep_bits[19] = {0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 2, 3, 7};
        for (int i = 0; i < nrle; i++) {
            cx_u32 s = rle[i] & 31;
            put(&D->w, clcode[s] | (cx_u64)(rle[i] >> 5) << cllen[s], cllen[s] + rep_bits[s]);
        }
        put_symbols(D, lcode, llen, dcode, dlen);
    }
    D->nsyms = 0;
    D->block = to;
    memset(D->lfreq, 0, sizeof D->lfreq);
    memset(D->dfreq, 0, sizeof D->dfreq);
    memset(D->kinds, 0, sizeof D->kinds);
    memset(D->new_kinds, 0, sizeof D->new_kinds);
    D->nkinds = D->new_nkinds = 0;
}

static inline void emit_literal(deflater* D, cx_u32 pos) {
    cx_u8 b = D->in[pos];
    D->new_kinds[(b >> 5 & 6) | (b & 1)]++;
    D->new_nkinds++;
    D->syms[D->nsyms++] = b;
    D->lfreq[b]++;
    if (D->nsyms == BLOCK_SYMS) flush_block(D, pos + 1, 0);
}

static inline void emit_match(deflater* D, cx_u32 pos, cx_u32 len, cx_u32 dist) {
    D->new_kinds[8 + (len >= 9)]++;
    D->new_nkinds++;
    D->syms[D->nsyms++] = 1u << 24 | dist << 8 | (len - 3);
    D->rep = dist;
    D->lfreq[257 + len_code[len - 3]]++;
    D->dfreq[dist_code(dist)]++;
    if (D->nsyms == BLOCK_SYMS) flush_block(D, pos + len, 0);
}

static void deflate_greedy(deflater* D, const level_cfg* c) {
    cx_u32 n = D->n, pos = 0, base = D->base;
    while (pos < n) {
        cx_u32 len = 0, dist = 0;
        if (pos + MIN_MATCH <= n) {
            cx_u32 h = hash4(D->in + pos, D->hbits), raw = D->head[h];
            D->prev[pos & D->wmask] = raw;
            D->head[h] = pos + base;
            if ((cx_u32)(raw - base) < pos) len = longest(D, pos, raw, MIN_MATCH - 1, &dist, c->chain, c->nice);
        }
        if (len >= MIN_MATCH) {
            emit_match(D, pos, len, dist);
            cx_u32 stop = pos + len;
            if (len <= c->nice)
                for (cx_u32 p = pos + 1; p < stop && p + MIN_MATCH <= n; p++) insert(D, p);
            pos = stop;
        } else {
            emit_literal(D, pos);
            pos++;
        }
    }
}

/* Whether the block should end at `pos`, as libdeflate's heuristic finds it: once SPLIT_EVERY
 * symbols are counted since it last looked, if their kinds' shares differ from the block's so far
 * by enough. That's 200/512 in all, more for a block of fewer than 8192 symbols and 10,000 bytes,
 * whose codes cost more for what they save, and less for each 4 KiB the block is long. Otherwise
 * those symbols join the block's. Each share is scaled by both counts, so it's all integers. */
static int block_should_end(deflater* D, cx_u32 pos) {
    if (D->new_nkinds < SPLIT_EVERY || pos - D->block < MIN_BLOCK || D->n - pos < MIN_BLOCK) return 0;
    if (D->nkinds > 0) {
        cx_u32 delta = 0;
        for (int i = 0; i < 10; i++) {
            cx_u32 expected = D->kinds[i] * D->new_nkinds, actual = D->new_kinds[i] * D->nkinds;
            delta += actual > expected ? actual - expected : expected - actual;
        }
        cx_u32 items = D->nkinds + D->new_nkinds, length = pos - D->block;
        cx_u32 cutoff = D->new_nkinds * 200 / 512 * D->nkinds;
        if (length < 10000 && items < 8192) cutoff += (cx_u32)((cx_u64)cutoff * (8192 - items) / 8192);
        if (delta + (length / 4096) * D->nkinds >= cutoff) return 1;
    }
    for (int i = 0; i < 10; i++) D->kinds[i] += D->new_kinds[i], D->new_kinds[i] = 0;
    D->nkinds += D->new_nkinds, D->new_nkinds = 0;
    return 0;
}

static inline int log2_of(cx_u32 v) { return 31 - __builtin_clz(v); }

/* The lazy levels. At each position: the longest match through the chain, or else one of three
 * bytes within FAR3. With one, the next position is searched half as hard, and its match taken
 * instead, after a literal, if it's longer by enough to pay for a farther distance: four for each
 * byte longer against one for each doubling of the distance, more than 2 in all. That goes on
 * until the next position has nothing better, then the match is taken and its other positions
 * go in the tables. */
static void deflate_lazy(deflater* D, const level_cfg* c) {
    cx_u32 n = D->n, pos = 0, base = D->base, depth = c->chain, nice = c->nice, max_lazy = c->max_lazy;
    cx_u32 half = depth > 1 ? depth >> 1 : 1;
    cx_u32 quarter = half > 1 ? half >> 1 : 1;
    while (pos < n) {
        if (block_should_end(D, pos)) flush_block(D, pos, 0);
        cx_u32 len = 0, dist = 0;
        if (pos + MIN_MATCH <= n) {
            cx_u32 cur_raw = pos + base;
            cx_u32 h3 = hash3(D->in + pos, D->h3bits), raw3 = D->head3[h3];
            D->head3[h3] = cur_raw;
            cx_u32 h = hash4(D->in + pos, D->hbits), raw = D->head[h];
            D->prev[pos & D->wmask] = raw;
            D->head[h] = cur_raw;
            cx_u32 rl = rep_match(D, pos);
            if ((cx_u32)(raw - base) < pos && rl < nice) {
                cx_u32 got = longest(D, pos, raw, MIN_MATCH - 1, &dist, depth, nice);
                if (got >= MIN_MATCH) len = got;
            }
            cx_u32 take = (rl >= MIN_MATCH) & (rl > len);
            len = take ? rl : len;
            dist = take ? D->rep : dist;
            cx_u32 c3 = raw3 - base;
            if (!len && c3 < pos && pos - c3 <= FAR3 && load32(D->in + c3) << 8 == load32(D->in + pos) << 8)
                len = 3, dist = pos - c3;
        }
        if (!len) {
            emit_literal(D, pos++);
            continue;
        }
        /* The match starts at `pos`; `next` is the first position not yet in the tables. */
        cx_u32 next = pos + 1;
        while (len < max_lazy && next + MIN_MATCH <= n) {
            cx_u32 at = next++;
            cx_u32 at_raw = at + base;
            if (len < 8 || depth >= 128) D->head3[hash3(D->in + at, D->h3bits)] = at_raw;
            cx_u32 h = hash4(D->in + at, D->hbits), raw = D->head[h];
            D->prev[at & D->wmask] = raw;
            D->head[h] = at_raw;
            cx_u32 floor = len > MIN_MATCH ? len - 1 : MIN_MATCH - 1, next_len = 0, next_dist = 0;
            cx_u32 rl = (len < 8 || depth >= 128) ? rep_match(D, at) : 0;
            if ((cx_u32)(raw - base) < at && rl < nice) {
                cx_u32 lazy_depth = len >= 8 ? quarter : half;
                cx_u32 got = longest(D, at, raw, floor, &next_dist, lazy_depth, nice);
                if (got > floor) next_len = got;
            }
            cx_u32 take = (rl > floor) & (rl > next_len);
            next_len = take ? rl : next_len;
            next_dist = take ? D->rep : next_dist;
            if (!(next_len >= len && 4 * (int)(next_len - len) + (log2_of(dist) - log2_of(next_dist)) > 2)) break;
            emit_literal(D, pos);
            pos = at, len = next_len, dist = next_dist;
        }
        emit_match(D, pos, len, dist);
        cx_u32 stop = pos + len;
        cx_u32 end_ins = stop;
        if (end_ins + MIN_MATCH > n) end_ins = n >= MIN_MATCH ? n - MIN_MATCH + 1 : 0;
        /* Skip head3 writes and middle inserts on non-max levels to cut hash work and keep chains
         * short, matching zlib-ng / libdeflate's max-insert heuristic. */
        if (depth >= 128) {
            for (cx_u32 p = next; p < end_ins; p++) insert_both(D, p);
        } else if (len <= 32) {
            for (cx_u32 p = next; p < end_ins; p++) insert(D, p);
        } else {
            cx_u32 head_end = next + 4 < end_ins ? next + 4 : end_ins;
            for (cx_u32 p = next; p < head_end; p++) insert(D, p);
            cx_u32 tail_start = end_ins > 4 ? end_ins - 4 : head_end;
            if (tail_start < head_end) tail_start = head_end;
            for (cx_u32 p = tail_start; p < end_ins; p++) insert(D, p);
        }
        pos = stop;
    }
}

/* At most how many bytes deflating `n` bytes takes: stored blocks, which a block falls back to
 * when nothing else is shorter, plus the wrapper, plus 8 for the last 8-byte store. */
cx_usize cx_deflate_bound(cx_usize n, cx_u32 format) {
    cx_usize wrap = format == F_ZLIB ? 6 : format == F_GZIP ? 18 : 0;
    return n + 6 * (n / 65535 + 1) + 6 * (n / BLOCK_SYMS + 2) + wrap + 16;
}

/* Per-thread reusable deflate scratch for inputs <= 256 KiB (hbits <= 15): eliminates per-call
 * large-block allocator contention and per-call memset of head/head3 via a monotonic 32-bit epoch. */
#define TLS_DEF_MAX 262144u
typedef struct {
    cx_u32 head[1u << 15];
    cx_u32 prev[WSIZE];
    cx_u32 syms[BLOCK_SYMS];
    cx_u32 head3[1u << H3BITS];
    cx_u32 epoch;
} deflate_tls;

#ifdef __wasm__
static deflate_tls wasm_def;
static int wasm_def_ready;
static deflate_tls* deflate_tls_get(void) {
    if (!wasm_def_ready) {
        wasm_def.epoch = 1;
        wasm_def_ready = 1;
    }
    return &wasm_def;
}
#else
static _Thread_local deflate_tls* tls_def;
static cx_u32 tls_def_ready;
#ifdef _WIN32
static int tls_def_exiting;
static DWORD tls_def_fls = FLS_OUT_OF_INDEXES;
static VOID WINAPI deflate_tls_free(PVOID p) {
    if (!p || __atomic_load_n(&tls_def_exiting, __ATOMIC_ACQUIRE)) return;
    free(p);
}
static void tls_def_exit(void) {
    __atomic_store_n(&tls_def_exiting, 1, __ATOMIC_RELEASE);
    DWORD idx = __atomic_exchange_n(&tls_def_fls, FLS_OUT_OF_INDEXES, __ATOMIC_ACQ_REL);
    if (idx != FLS_OUT_OF_INDEXES) FlsFree(idx);
}
static void tls_def_init(void) {
    atexit(tls_def_exit);
    __atomic_store_n(&tls_def_fls, FlsAlloc(deflate_tls_free), __ATOMIC_RELEASE);
}
#elif defined(__APPLE__)
extern void _tlv_atexit(void (*fn)(void*), void* arg);
static void deflate_tls_free(void* p) { free(p); }
static void tls_def_init(void) {}
#else
static int tls_def_exiting;
static pthread_key_t tls_def_key;
static int tls_def_key_ready;
static void deflate_tls_free(void* p) {
    if (!p || __atomic_load_n(&tls_def_exiting, __ATOMIC_ACQUIRE)) return;
    free(p);
}
static void tls_def_exit(void) {
    __atomic_store_n(&tls_def_exiting, 1, __ATOMIC_RELEASE);
    if (__atomic_exchange_n(&tls_def_key_ready, 0, __ATOMIC_ACQ_REL)) pthread_key_delete(tls_def_key);
}
static void tls_def_init(void) {
    atexit(tls_def_exit);
    if (pthread_key_create(&tls_def_key, deflate_tls_free) == 0) {
        __atomic_store_n(&tls_def_key_ready, 1, __ATOMIC_RELEASE);
    }
}
#endif

static deflate_tls* deflate_tls_get(void) {
    deflate_tls* tl = tls_def;
    if (tl) return tl;
    once(&tls_def_ready, tls_def_init);
    tl = (deflate_tls*)calloc(1, sizeof(deflate_tls));
    if (!tl) return NULL;
    tl->epoch = 1;
    tls_def = tl;
#ifdef _WIN32
    DWORD idx = __atomic_load_n(&tls_def_fls, __ATOMIC_ACQUIRE);
    if (idx != FLS_OUT_OF_INDEXES) FlsSetValue(idx, tl);
#elif defined(__APPLE__)
    _tlv_atexit(deflate_tls_free, tl);
#else
    if (__atomic_load_n(&tls_def_key_ready, __ATOMIC_ACQUIRE)) pthread_setspecific(tls_def_key, tl);
#endif
    return tl;
}
#endif

/* Deflates in[0..n), n below 2^32, at `level` 0 to 9, into `out`, which has room for
 * cx_deflate_bound(n, format) bytes. Returns how many it wrote. */
cx_usize cx_deflate(const cx_u8* in, cx_usize n, cx_u32 format, cx_u32 level, cx_u8* out) {
    once(&tables_ready, tables_init);
    cx_u8* o = out;
    if (format == F_ZLIB) {
        /* CINFO 7 for a 32 KiB window, and FLEVEL as zlib sets it, which Java's output has. */
        cx_u32 flevel = level < 2 ? 0 : level < 6 ? 1 : level == 6 ? 2 : 3;
        cx_u32 h = 0x78 << 8 | flevel << 6;
        h += (31 - h % 31) % 31;
        *o++ = (cx_u8)(h >> 8), *o++ = (cx_u8)h;
    } else if (format == F_GZIP) {
        static const cx_u8 head[10] = {0x1f, 0x8b, 8, 0, 0, 0, 0, 0, 0, 0xff};
        memcpy(o, head, 10);
        o += 10;
    }
    if (level > 9) level = 9;
    deflater D;
    memset(&D, 0, sizeof D);
    D.in = in, D.n = (cx_u32)n, D.w.p = o;
    if (level == 0) {
        put_stored(&D, 0, (cx_u32)n, 1);
    } else {
        cx_u32 hbits = 8;
        cx_u32 max_hbits = n <= 49152u ? 14 : 15;
        while (hbits < max_hbits && (1u << hbits) < n) hbits++;
        cx_u32 h3bits = hbits < H3BITS ? hbits : H3BITS;
        cx_u32 wsize = n < WSIZE ? (1u << hbits < WSIZE ? 1u << hbits : WSIZE) : WSIZE;
        cx_u32 nsyms = n < BLOCK_SYMS ? (cx_u32)n + 1 : BLOCK_SYMS;
        cx_u32 lazy = level >= LAZY_FROM, n3 = lazy ? 1u << h3bits : 0;
        deflate_tls* tl = n <= TLS_DEF_MAX ? deflate_tls_get() : NULL;
        void* mem = NULL;
        cx_usize mem_size = 0;
        if (tl) {
            if (tl->epoch > 0xFFFFFFFFu - ((cx_u32)n + 2u)) {
                memset(tl->head, 0, sizeof tl->head);
                memset(tl->head3, 0, sizeof tl->head3);
                tl->epoch = 1;
            }
            D.base = tl->epoch;
            tl->epoch += (cx_u32)n + 1u;
            D.head = tl->head;
            D.prev = tl->prev;
            D.syms = tl->syms;
            D.head3 = tl->head3;
            D.hbits = hbits, D.h3bits = h3bits, D.wmask = wsize - 1;
        } else {
            mem_size = ((cx_usize)(1u << hbits) + wsize + nsyms + n3) * sizeof(cx_u32);
            mem = cx_alloc(mem_size);
            D.base = 1;
            D.head = (cx_u32*)mem;
            D.prev = D.head + (1u << hbits);
            D.syms = D.prev + wsize;
            D.head3 = D.syms + nsyms;
            D.hbits = hbits, D.h3bits = h3bits, D.wmask = wsize - 1;
            memset(D.head, 0, (cx_usize)(1u << hbits) * sizeof(cx_u32));
            memset(D.head3, 0, (cx_usize)n3 * sizeof(cx_u32));
        }
        if (lazy) deflate_lazy(&D, &levels[level]);
        else deflate_greedy(&D, &levels[level]);
        flush_block(&D, (cx_u32)n, 1);
        if (mem) cx_free(mem, mem_size);
    }
    put_align(&D.w);
    o = D.w.p;
    if (format == F_ZLIB) {
        cx_u32 a = cx_zlib_adler32(1, in, n);
        *o++ = (cx_u8)(a >> 24), *o++ = (cx_u8)(a >> 16), *o++ = (cx_u8)(a >> 8), *o++ = (cx_u8)a;
    } else if (format == F_GZIP) {
        cx_u32 c = cx_zlib_crc32(0, in, n), s = (cx_u32)n;
        for (int i = 0; i < 4; i++) *o++ = (cx_u8)(c >> 8 * i);
        for (int i = 0; i < 4; i++) *o++ = (cx_u8)(s >> 8 * i);
    }
    return (cx_usize)(o - out);
}
