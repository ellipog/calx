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
 * Deflating takes the whole input too. Level 1 looks up each place's first bytes in a table of the
 * last place with the same, and takes what it finds. Levels 2 to 9 plan 4 KiB at a time, backwards,
 * for the fewest bits, as "the planned levels" below has it: 2 to 6 alike, as planning is quicker
 * than the searching that levels below 6 saved on, and 7 to 9 look at more matches. The symbols are
 * cut into blocks where their kinds change, and each block gets its own Huffman code, the fixed
 * code, or no code, whichever is shortest.
 *
 * Words are read and written little-endian, as every target Calx has is.
 *
 * Deflating is written after Blood's (https://github.com/anomalyco/blood, std/compress/deflate),
 * which plans by cost as Zstandard's optimal parser does. Blood's notice follows:
 *
 * Copyright (c) 2026 Anomaly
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
/* What a symbol's low nine bits count as: a literal as itself, and a length by its code. */
static cx_u16 count_of[512];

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
    for (cx_u32 s = 0; s < 512; s++) count_of[s] = (cx_u16)(s < 256 ? s : 257 + len_code[s - 256]);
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
#define MIN_MATCH 4 /* level 1's */
#define MAX_MATCH 258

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
    /* The block being written: its first byte, its symbols, and how often each comes. A symbol is a
     * literal's byte, or 253 + a length in the low nine bits, the distance less 1 in the next 15,
     * and the distance's code and 1 from bit 24 on. */
    cx_u32 block;
    const cx_u32* syms;
    cx_u32 nsyms;
    cx_u32 lfreq[286], dfreq[30];
    bitout w;
} deflater;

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

/* Sorts v by its frequency, above bit 9, and where that's the same leaves it in order: a pass for
 * each 8 bits of it there are. `tmp` is as long, and what's returned is one or the other. */
static cx_u32* sort_counts(cx_u32* v, cx_u32* tmp, cx_u32 m, cx_u32 top) {
    for (cx_u32 shift = 9; top; shift += 8, top >>= 8) {
        cx_u32 at[256] = {0}, most = top < 255 ? top : 255, sum = 0;
        for (cx_u32 i = 0; i < m; i++) at[v[i] >> shift & 255]++;
        for (cx_u32 b = 0; b <= most; b++) {
            cx_u32 c = at[b];
            at[b] = sum, sum += c;
        }
        for (cx_u32 i = 0; i < m; i++) tmp[at[v[i] >> shift & 255]++] = v[i];
        cx_u32* t = v;
        v = tmp, tmp = t;
    }
    return v;
}

/* Huffman code lengths of at most `limit` bits for the symbols with these frequencies; 0 for a
 * symbol that isn't used. The code is made with two queues: the leaves sorted by frequency, and
 * the inner nodes in the order they're made, which is sorted too. If it comes out too deep, codes
 * past the limit are moved up and others moved down until the lengths fit again. Then the lengths
 * go to the leaves in order, the longest to the rarest. At least two symbols get codes, so the
 * code is complete. */
static void code_lengths(const cx_u32* freq, int n, int limit, cx_u8* lens) {
    cx_u32 buf_a[288], buf_b[288], top = 0;
    int m = 0;
    for (int s = 0; s < n; s++) {
        cx_u32 f = freq[s];
        buf_a[m] = f << 9 | (cx_u32)s;
        m += f != 0;
        top = f > top ? f : top;
    }
    memset(lens, 0, (size_t)n);
    if (m < 2) {
        /* One symbol or none: give two a one-bit code. */
        int a = m ? (int)(buf_a[0] & 511) : 0;
        lens[a] = 1;
        lens[a == 0 ? 1 : 0] = 1;
        return;
    }
    const cx_u32* leaf = sort_counts(buf_a, buf_b, (cx_u32)m, top);
    /* Each inner node is made of the two least of both queues, whose ends are more than any. */
    cx_u32 weight[289], inner[289];
    cx_u16 up_leaf[289], up_inner[289];
    for (int i = 0; i < m; i++) weight[i] = leaf[i] >> 9;
    weight[m] = 0xffffffffu;
    cx_usize li = 0, ni = 0;
    inner[0] = 0xffffffffu;
    for (int k = 0; k < m - 1; k++) {
        cx_u32 sum = 0;
        for (int t = 0; t < 2; t++) {
            cx_u32 a = weight[li], b = inner[ni];
            cx_bool is_leaf = a <= b;
            /* Only one of these moves on, so what the other writes is written again. */
            up_leaf[li] = (cx_u16)k, up_inner[ni] = (cx_u16)k;
            sum += is_leaf ? a : b;
            li += is_leaf, ni += !is_leaf;
        }
        inner[k] = sum, inner[k + 1] = 0xffffffffu;
    }
    cx_u8 depth[289];
    cx_u32 count[32] = {0};
    depth[m - 2] = 0;
    for (int k = m - 3; k >= 0; k--) depth[k] = depth[up_inner[k]] + 1;
    for (int i = 0; i < m; i++) {
        cx_u32 d = depth[up_leaf[i]] + 1u;
        count[d < 31 ? d : 31]++;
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
    cx_u16 used[288];
    int m = 0;
    for (int s = 0; s < n; s++) used[m] = (cx_u16)s, m += lens[s] != 0;
    for (int i = 0; i < m; i++) codes[used[i]] = (cx_u16)(__builtin_bitreverse16(next[lens[used[i]]]++) >> (16 - lens[used[i]]));
}

/* The code length code's symbols for the lengths, run-length coded: 16 repeats the last length
 * 3 to 6 times, 17 gives 3 to 10 zeros and 18 gives 11 to 138. Each is the symbol, with the
 * repeat's extra bits above bit 5. Returns how many. */
static int rle_lengths(const cx_u8* lens, int n, cx_u16* out) {
    int k = 0;
    for (int i = 0; i < n;) {
        cx_u8 v = lens[i];
        /* `lens` has 8 more bytes after it, which are no length. */
        int run = 0;
        for (;;) {
            cx_u64 x = load64(lens + i + run) ^ v * 0x0101010101010101ull;
            run += x ? __builtin_ctzll(x) >> 3 : 8;
            if (x) break;
        }
        i += run;
        if (run < 3) {
            /* Most are, and one or two are written alike. */
            out[k] = out[k + 1] = v;
            k += run;
            continue;
        }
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
        if (len) memcpy(p + 4, D->in + from, len); /* an empty input may be null */
        D->w.p = p + 4 + len;
        from += len;
    } while (from < to);
}

/* Writes the symbols and the block's end. Each has two parts, a literal or a length, and a distance,
 * which a literal has none of: both are a code, its extra bits above it, from a table made for the
 * block, so nothing here depends on which kind a symbol is. Two go out with one store when they
 * fit, as most do. */
static void put_symbols(deflater* D, const cx_u16* lcode, const cx_u8* llen, const cx_u16* dcode, const cx_u8* dlen) {
    cx_u32 first[512], mul[32] = {0}, less[32] = {0};
    cx_u8 first_len[512], far_len[32] = {0};
    for (cx_u32 s = 0; s < 256; s++) first[s] = lcode[s], first_len[s] = llen[s];
    for (cx_u32 k = 0; k < 29; k++) {
        cx_u32 from = len_base[k], end = k == 28 ? 259 : k == 27 ? 258 : len_base[k + 1], code = lcode[257 + k], l = llen[257 + k];
        for (cx_u32 len = from; len < end; len++) first[253 + len] = code | (len - from) << l, first_len[253 + len] = (cx_u8)(l + len_extra[k]);
    }
    /* A distance's part is (dist - its code's first) << the code's length | the code. The symbol from
     * bit 9 on is dist - 1 with the code above it, which `less` takes off as well. */
    for (cx_u32 k = 0; k < 30; k++) {
        mul[k + 1] = 1u << dlen[k];
        less[k + 1] = ((cx_u32)dist_base[k] - 1 + ((k + 1) << 15)) * mul[k + 1] - dcode[k];
        far_len[k + 1] = dlen[k] + dist_extra[k];
    }
    cx_u8* wp = D->w.p;
    cx_u64 bits = D->w.bits;
    cx_u32 bn = D->w.n;
#define SEND() (store64(wp, bits), wp += bn >> 3, bits >>= bn & 56, bn &= 7)
    SEND();
    const cx_u32 *s = D->syms, *end = s + D->nsyms;
#define PART_OF(v) ((cx_u64)(((v) >> 9) * mul[(v) >> 24] - less[(v) >> 24]) << first_len[(v) & 511] | first[(v) & 511])
#define LEN_OF(v) ((cx_u32)first_len[(v) & 511] + far_len[(v) >> 24])
    while (end - s >= 2) {
        cx_u32 a = s[0], b = s[1];
        bits |= PART_OF(a) << bn;
        cx_u32 to = bn + LEN_OF(a), both = to + LEN_OF(b);
        if (__builtin_expect(both > 63, 0)) {
            bn = to, s++;
            SEND();
            continue;
        }
        bits |= PART_OF(b) << to;
        bn = both, s += 2;
        SEND();
    }
    if (s < end) {
        bits |= PART_OF(*s) << bn;
        bn += LEN_OF(*s);
        SEND();
    }
    bits |= (cx_u64)lcode[256] << bn;
    bn += llen[256];
    SEND();
#undef SEND
#undef PART_OF
#undef LEN_OF
    D->w.p = wp;
    D->w.bits = bits;
    D->w.n = bn;
}

/* Writes the symbols as one block covering in[D->block..to), in whichever of the three kinds is
 * shortest. */
static void flush_block(deflater* D, cx_u32 to, int last) {
    D->lfreq[256] = 1;
    cx_u8 llen[286], dlen[30], cllen[19];
    cx_u16 lcode[286], dcode[30], clcode[19];
    code_lengths(D->lfreq, 286, 15, llen);
    code_lengths(D->dfreq, 30, 15, dlen);
    int nl = 286, nd = 30;
    while (nl > 257 && llen[nl - 1] == 0) nl--;
    while (nd > 1 && dlen[nd - 1] == 0) nd--;
    cx_u8 all[316 + 8];
    memcpy(all, llen, (size_t)nl);
    memcpy(all + nl, dlen, (size_t)nd);
    memset(all + nl + nd, 255, 8);
    cx_u16 rle[316 + 1];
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
}

/* --- the planned levels ---
 * From level 2 on, each PART bytes are planned as a whole: from the last byte back to the first,
 * the cheapest way to write the rest of the part is a literal or the match there, and what follows
 * it, which is known already. The costs are what the symbols lately written would take in bits. A
 * match is kept for each place before it that it reaches back to, so a long one is searched for
 * once, and mostly only the last place with the same few bytes is looked at: with a match known at
 * every place, the plan makes up for not searching. The symbols are then cut into blocks by joining
 * neighbours for as long as that saves bits.
 *
 * Zstandard's optimal parser plans by cost. Doing it backwards in parts with one match a place, the
 * cost and the symbol in one number, and the way blocks are joined, is how Blood's deflate has it
 * (https://github.com/anomalyco/blood, std/compress/deflate, MIT license, Copyright (c) 2026
 * Anomaly), and this is written after that. */
#define PART 4096u
#define PLACES 65536u
/* Where a symbol's count is: the lengths and literals as deflate numbers them, and then the
 * distances. The last stands for a literal's distance, and means nothing. */
#define COUNTS 320u
#define COUNT_DIST 288u
/* Room for symbols that wait to be written, and for marks, one each APART symbols at the least, where
 * a block may end. */
#define ROOM 32768u
#define MARKS 40u
#define APART 1024u
#define STRETCH 1024u /* how many bytes are taken between looks at the room */
#define PAD 16u /* at least 9, as lead[0] = -1 reads 8 bytes before part - 1 */
/* The multiplier of a hash of the first `key` bytes. */
#define FACTOR(key) (0x9E3779B185EBCA87ull << (64 - 8 * (key)))

typedef struct {
    cx_u64 costs[2 + PART + MAX_MATCH + 1]; /* what a place and all after it cost, in the upper half, from the third on */
    /* These have the cost in their upper half, in 1/256 bits, and what they add to the symbol in
     * the lower, so one sum has both. */
    cx_u64 lit_cost[256], len_costs[2 + MAX_MATCH + 1], down_cost[MAX_MATCH + 1], dist_cost[32];
    cx_u32 step[PART];      /* the symbol each place starts with */
    cx_i32 lead[2][PART];   /* where the match for each place is, from the part's start */
    cx_u32 tag[2][PART];    /* and what its distance adds to the symbol */
    /* How often each symbol came lately, in all, and in all when `lately` was worked out. */
    cx_u32 lately[COUNTS], seen[COUNTS], learnt[COUNTS];
    cx_u32 mark_sym[MARKS], mark_at[MARKS], marks, count; /* a mark's symbol and byte */
    cx_u32 rows[MARKS][COUNTS]; /* `seen` at each */
    cx_u32 syms[ROOM];
    cx_u8 early[PAD + WSIZE + PART + 16]; /* the first bytes, with some before them that can be read */
    /* The low 16 bits of the last place before each with the same hash, and of the last with each. */
    cx_u16 link[2][PLACES];
    union {
        cx_u16 head[2][1u << 17];
        cx_u32 table[1u << 16]; /* level 1's */
    };
} planner;

typedef struct {
    cx_u8 key_dear, key_cheap, short_dear, short_cheap; /* how many bytes a hash is of */
    /* A match this long is looked at whole, and how many more are tried then. One with more than
     * `cover` bytes before the place is taken for all it covers. */
    cx_u8 whole, depth, cover;
} effort;

/* log2(v) in 1/256 bits, v below 2^24, and 0 for 0: a float has its whole part, and a parabola the
 * rest. */
static inline cx_u32 log2_cost(cx_u32 v) {
    union { float f; cx_u32 u; } x;
    x.f = (float)(cx_i32)(v < 1 ? 1 : v > 0xffffff ? 0xffffff : v);
    cx_u32 line = (x.u >> 15) - (127u << 8), part = line & 255;
    return line + (part * (256 - part) * 88 >> 16);
}

static cx_u32 sum_of(const cx_u32* v, cx_u32 n) {
    cx_u32 s = 0;
    for (cx_u32 i = 0; i < n; i++) s += v[i];
    return s;
}

static inline cx_u32 symbol_cost(cx_u32 all, cx_u32 count, cx_u32 extra) {
    cx_u32 c = all - log2_cost(count);
    return ((cx_i32)c < 256 ? 256 : c > 3328 ? 3328 : c) + (extra << 8);
}

/* What each symbol costs, from how often it came lately. */
static __attribute__((noinline)) void plan_costs(planner* P) {
    const cx_u32* c = P->lately;
    cx_u32 all = log2_cost(sum_of(c, 286)), all_d = log2_cost(sum_of(c + COUNT_DIST, 30)), lit[256];
    for (cx_u32 s = 0; s < 256; s++) lit[s] = symbol_cost(all, c[s], 0);
    for (cx_u32 s = 0; s < 256; s++) P->lit_cost[s] = (cx_u64)lit[s] << 32 | s;
    const cx_u64 never = (cx_u64)1 << 60;
    cx_u64* len_cost = P->len_costs + 2;
    for (cx_u32 j = 0; j < 5; j++) P->len_costs[j] = never;
    for (cx_u32 k = 0; k < 29; k++) {
        cx_u64 v = (cx_u64)symbol_cost(all, c[257 + k], len_extra[k]) << 32;
        cx_u32 end = k == 28 ? 259 : k == 27 ? 258 : len_base[k + 1];
        for (cx_u32 len = len_base[k]; len < end; len++) len_cost[len] = P->down_cost[MAX_MATCH - len] = v | (253 + len);
    }
    P->dist_cost[0] = never;
    for (cx_u32 s = 0; s < 30; s++) P->dist_cost[s + 1] = (cx_u64)symbol_cost(all_d, c[COUNT_DIST + s], dist_extra[s]) << 32;
}

/* What's expected before anything is written: the first bytes' literals, and short matches. */
static void plan_expect(planner* P, const cx_u8* in, cx_u32 n) {
    cx_u32 len = n < PART ? n : PART;
    for (cx_u32 s = 0; s < COUNTS; s++) P->lately[s] = 8;
    for (cx_u32 i = 0; i < len; i++) P->lately[in[i]] += 2;
    for (cx_u32 j = 0; j < 30; j++) P->lately[257 + j] = (len + 1024) / (3 * j + 3), P->lately[COUNT_DIST + j] = j + 10;
}

static __attribute__((noinline)) void plan_learn(planner* P) {
    for (cx_u32 s = 0; s < COUNTS; s++) {
        cx_u32 now = P->seen[s];
        P->lately[s] = ((P->lately[s] * 3 >> 2) + ((now - P->learnt[s]) << 3)) | 1;
        P->learnt[s] = now;
    }
}

/* Whether literals cost 6.5 bits or more, where few matches are long and a hash is of fewer bytes. */
static int literals_dear(const planner* P, int were) {
    cx_u32 all = sum_of(P->lately, 256), less = 0;
    if (all <= 8192) return 0;
    for (cx_u32 s = 0; s < 256; s++) less += P->lately[s] * log2_cost(P->lately[s]);
    return all * log2_cost(all) - less > all * (were ? 1600u : 1664u);
}

/* Forgets what came lately when it had few matches, as the costs then see to it that few come. */
static int plan_doubt(planner* P) {
    if (sum_of(P->lately + 257, 29) * 32 >= sum_of(P->lately, 256)) return 0;
    for (cx_u32 s = 0; s < 256; s++) P->lately[s] = 8;
    for (cx_u32 j = 0; j < 30; j++) P->lately[257 + j] = 1024 / (3 * j + 3), P->lately[COUNT_DIST + j] = j + 10;
    return 1;
}

/* Links the places in from..to, all in one part, to the last with its hash of `key` bytes. */
static __attribute__((noinline)) void plan_link(cx_u16* link, cx_u16* head, const cx_u8* in, cx_u32 from, cx_u32 to, cx_u32 key, cx_u32 bits) {
    const cx_u64 factor = FACTOR(key);
    const cx_u32 shift = 64 - bits;
    const cx_u8* p = in + from;
    link += from & (PLACES - 1);
    for (cx_usize i = 0, n = to - from; i < n; i++) {
        cx_usize h = (load64(p + i) * factor) >> shift;
        link[i] = head[h];
        head[h] = (cx_u16)(from + i);
    }
}

/* Where each place's link leads and its distance's symbol, which a float's exponent and highest
 * bit give. A place with none within the window gets the byte before it. */
static __attribute__((noinline)) void plan_lay_out(const cx_u16* link, cx_u32 from, cx_u32 len, cx_i32* lead, cx_u32* tag) {
    const cx_u16 start = (cx_u16)(from - 1);
    for (cx_u32 k = 0; k < len; k++) {
        cx_u16 raw = (cx_u16)(start + (cx_u16)k - link[k]);
        cx_i32 back = raw < 32768 ? raw : 0;
        union { float f; cx_i32 i; } x;
        x.f = (float)(back << 1 | 1);
        cx_i32 s = (x.i >> 22) - 255;
        lead[k] = (cx_i32)k - 1 - back;
        tag[k] = (cx_u32)back << 9 | (cx_u32)(s < 1 ? 1 : s) << 24;
    }
}

typedef struct {
    cx_u32 back, len, behind;
} long_match;

/* The match for `i`, `back` + 1 before it and of `len` bytes or more: how long it is, or a longer
 * one of `depth` before it with its hash, and how many bytes before `i` match as well. */
static __attribute__((noinline)) long_match plan_long(const planner* P, const cx_u8* in, cx_u32 i, cx_u32 n, cx_u32 back, cx_u32 len, cx_u32 depth, cx_u32 most) {
    const cx_u8* cur = in + i;
    const cx_u32 max = n - i < MAX_MATCH ? n - i : MAX_MATCH;
    cx_u32 best = back;
    /* One that reaches before the input matched the pad there, and isn't taken in the end. */
    if (back >= i) return (long_match){back, len, 0};
    len += match_len(cur - back - 1 + len, cur + len, max - len);
    for (cx_u32 gone = back, at = i - back - 1; depth && len < max; depth--) {
        /* `at` is the last place looked at; what's linked from it is before it. */
        cx_u32 to = P->link[0][at & (PLACES - 1)];
        cx_u32 b = (i - 1 - to) & 0xffff;
        if (b <= gone || b >= WSIZE || b >= i) break;
        gone = b, at = i - b - 1;
        const cx_u8* m = in + at;
        if (load32(m + len - 3) == load32(cur + len - 3)) {
            cx_u32 got = match_len(m, cur, max);
            if (got > len) len = got, best = b;
        }
    }
    if (most > i - best - 1) most = i - best - 1;
    const cx_u8* was = cur - best - 1;
    cx_u32 behind = 0;
    while (behind + 8 <= most) {
        cx_u64 y = load64(cur - behind - 8) ^ load64(was - behind - 8);
        if (y) return (long_match){best, len, behind + ((cx_u32)__builtin_clzll(y) >> 3)};
        behind += 8;
    }
    while (behind < most && cur[-1 - (cx_i32)behind] == was[-1 - (cx_i32)behind]) behind++;
    return (long_match){best, len, behind};
}

/* Takes a match for every place in first..last, which it covers up to `end`. */
static __attribute__((noinline)) void plan_cover(planner* P, cx_usize first, cx_usize last, cx_usize end, cx_u64 price) {
    cx_usize whole = end > first + MAX_MATCH ? end - MAX_MATCH : first;
    cx_u64* const cost = P->costs + 2;
    const cx_u64 rest = cost[end] + price;
    for (cx_usize j = whole; j <= last; j++) cost[j] = (P->down_cost[MAX_MATCH + j - end] + rest) >> 32 << 32;
    for (cx_usize j = whole; j <= last; j++) P->step[j] = (cx_u32)P->down_cost[MAX_MATCH + j - end] + (cx_u32)price;
    cx_u64 one = P->down_cost[0] + price, more = one >> 32 << 32;
    for (cx_usize j = whole; j-- > first;) cost[j] = cost[j + MAX_MATCH] + more, P->step[j] = (cx_u32)one;
}

static cx_usize row_len(const cx_u8* in, cx_u32 i, cx_u32 n, cx_u32 row) {
    return match_len(in + i - row, in + i, n - i < MAX_MATCH ? n - i : MAX_MATCH);
}

/* Plans the `len` bytes at `part`, which are in[from..], back to `least`. `whole` is how many bytes
 * a match has to have for the rest of it to be looked at. `both` has the second link for each place
 * tried as well, and `row` the place that many bytes before, if it's not 0. */
static inline __attribute__((always_inline)) void plan_run(planner* P, const cx_u8* part, const cx_u8* in, cx_u32 n, cx_u32 from, cx_usize len, cx_usize least, const effort* e, cx_u32 depth, cx_u32 whole, cx_bool both, cx_u32 row) {
    cx_u64* const cost = P->costs + 2;
    const cx_i32* const lead = P->lead[0];
    const cx_u32 cover = row ? MAX_MATCH : e->cover; /* a cover would pass over the rows */
    memset(cost + len, 0, (MAX_MATCH + 1) * sizeof(cx_u64));
    cx_usize k = len;
    /* What's after the place costs, kept here, as reading it back from `cost` would make each place
     * wait for the one before. */
    cx_u64 rest = 0, price = 0;
    /* The last bytes, too few to look at 8 of, are literals. */
    while (k > least && from + k + 7 > n) {
        k--;
        cx_u64 c = rest + P->lit_cost[part[k]];
        P->step[k] = (cx_u32)c;
        cost[k] = rest = c >> 32 << 32;
    }
    /* The match held: from bit 23 on how long it is from here, and from bit 3 on for how many more
     * places before, as counting a difference's zero bits has it. */
    cx_u32 held = 0;
    /* How many bytes from here on are as they were a row before, and what that distance costs. */
    cx_usize same = 0;
    cx_u64 row_price = 0;
    if (row) {
        cx_u32 s = dist_code(row) + 1;
        row_price = P->dist_cost[s] + ((row - 1) << 9 | s << 24);
        same = row_len(in, from + (cx_u32)k, n, row);
    }
    while (k > least) {
        k--;
        const cx_u8 *cur = part + k, *was = part + lead[k];
        cx_u64 bytes = load64(cur), x = load64(was) ^ bytes, y = load64(was - 8) ^ load64(cur - 8);
        cx_u32 ahead, behind = y ? (cx_u32)__builtin_clzll(y) : 64;
        if (whole == 4) ahead = (cx_u32)x ? (cx_u32)__builtin_ctz((cx_u32)x) : 32;
        else ahead = x ? (cx_u32)__builtin_ctzll(x) : 64;
        cx_u32 found = ahead << 20 | behind, tag = P->tag[0][k];
        cx_u64 own = P->dist_cost[tag >> 24] + tag;
        held = held & 0xffff8 ? held + (8u << 20) - 8 : 0;
        cx_bool better = held < found;
        price = __builtin_unpredictable(better) ? own : price;
        held = __builtin_unpredictable(better) ? found : held;
        cx_usize l = held >> 23;
        if (__builtin_expect(l == whole, 0)) {
            long_match m = plan_long(P, in, from + (cx_u32)k, n, (cx_u32)price >> 9 & 0x7fff, whole, depth, (cx_u32)k);
            price = P->dist_cost[dist_code(m.back + 1) + 1] + (m.back << 9 | (cx_u32)(dist_code(m.back + 1) + 1) << 24);
            if (m.behind > cover || m.behind + m.len > MAX_MATCH) {
                plan_cover(P, k - m.behind, k, k + m.len, price);
                k -= m.behind;
                held = 0;
                rest = cost[k];
                if (row) same = row_len(in, from + (cx_u32)k, n, row);
                continue;
            }
            held = m.len << 23 | m.behind << 3;
            l = m.len;
        }
        /* The least of a literal, the match, and the match less a byte. */
        const cx_u64 *to = cost + k + l, *by = P->len_costs + 2 + l;
        cx_u64 a = to[0] + by[0], b = to[-1] + by[-1], c = rest + P->lit_cost[bytes & 255];
        a = a < b ? a : b;
        if (both) {
            cx_u64 d = to[-2] + by[-2];
            a = a < d ? a : d;
            x = load64(part + P->lead[1][k]) ^ bytes;
            cx_usize s = (x ? (cx_usize)__builtin_ctzll(x) : 64) >> 3;
            cx_u32 t = P->tag[1][k];
            const cx_u64 *to2 = cost + k + s, *by2 = P->len_costs + 2 + s;
            cx_u64 f = to2[0] + by2[0], g = to2[-1] + by2[-1];
            f = (f < g ? f : g) + P->dist_cost[t >> 24] + t;
            c = f < c ? f : c;
        }
        a += price;
        c = a < c ? a : c;
        if (row) {
            same = cur[0] == cur[-(cx_isize)row] ? same + 1 : 0;
            same -= same > MAX_MATCH;
            const cx_u64 *to3 = cost + k + same, *by3 = P->len_costs + 2 + same;
            cx_u64 f = to3[0] + by3[0], g = to3[-1] + by3[-1];
            f = (f < g ? f : g) + row_price;
            c = f < c ? f : c;
        }
        P->step[k] = (cx_u32)c;
        cost[k] = rest = c >> 32 << 32;
    }
}

static __attribute__((noinline)) void plan_one(planner* P, const cx_u8* part, const cx_u8* in, cx_u32 n, cx_u32 from, cx_usize len, cx_usize least, const effort* e, cx_u32 depth) {
    plan_run(P, part, in, n, from, len, least, e, depth, 8, 0, 0);
}
static __attribute__((noinline)) void plan_two(planner* P, const cx_u8* part, const cx_u8* in, cx_u32 n, cx_u32 from, cx_usize len, cx_usize least, const effort* e, cx_u32 depth) {
    plan_run(P, part, in, n, from, len, least, e, depth, 8, 1, 0);
}
static __attribute__((noinline)) void plan_all(planner* P, const cx_u8* part, const cx_u8* in, cx_u32 n, cx_u32 from, cx_usize len, cx_usize least, const effort* e, cx_u32 depth) {
    plan_run(P, part, in, n, from, len, least, e, depth, 4, 1, 0);
}
static __attribute__((noinline)) void plan_rows(planner* P, const cx_u8* part, const cx_u8* in, cx_u32 n, cx_u32 from, cx_usize len, cx_usize least, const effort* e, cx_u32 depth, cx_u32 row) {
    if (e->short_dear) plan_run(P, part, in, n, from, len, least, e, depth, 4, 1, row);
    else plan_run(P, part, in, n, from, len, least, e, depth, 8, 0, row);
}

/* The distance an image's rows or a table's have, if what's one row back matches far better than what's
 * nearest, or 0. The nearest match is seldom that one in an image of few colours, where the same few
 * bytes come all the time. It's found as the longest match of one of 8 places, and is the one that
 * matches the most of all 8. */
#define ROW_LOOK 64u
static __attribute__((noinline)) cx_u32 row_of(const planner* P, const cx_u8* in, cx_u32 from, cx_u32 patience) {
    cx_u32 best_row = 0, best_sum = 0, near_sum = 0;
    for (cx_u32 j = 0; j < 8; j++) {
        cx_u32 i = from + 200 + 480 * j, at = i, last = 0, best = 7, dist = 0;
        /* Where there's one every few bytes, it takes many to get a row back. */
        for (cx_u32 tries = 0, most = 16; tries < most; tries++) {
            cx_u32 d = (i - P->link[0][at & (PLACES - 1)]) & 0xffff;
            if (d <= last || d > WSIZE || d > i) break;
            last = d, at = i - d;
            if (tries == 15 && d < 2048) most = patience;
            if (tries == 0) near_sum += match_len(in + at, in + i, ROW_LOOK);
            if (load32(in + at + best - 3) != load32(in + i + best - 3)) continue;
            cx_u32 got = match_len(in + at, in + i, ROW_LOOK);
            if (got > best) best = got, dist = d;
            if (got == ROW_LOOK) break;
        }
        /* Most data shows nothing at the first places, and isn't looked at further. */
        if (j == 3 && !best_sum) return 0;
        if (dist <= 16 || dist == best_row || dist > from || best < 24) continue;
        cx_u32 sum = 0;
        for (cx_u32 k = 0; k < 8; k++) sum += match_len(in + from + 200 + 480 * k - dist, in + from + 200 + 480 * k, ROW_LOOK);
        if (sum > best_sum) best_sum = sum, best_row = dist;
    }
    return best_sum >= 8 * 16 && best_sum * 2 >= near_sum * 3 ? best_row : 0;
}

/* --- cutting the symbols into blocks --- */

static cx_u32 weigh(const cx_u32* a, const cx_u32* b, cx_u32 n) {
    cx_u32 all = 0, top = 0, less = 0;
    for (cx_u32 s = 0; s < n; s++) {
        cx_u32 c = b[s] - a[s];
        all += c, top = c > top ? c : top;
        less += c ? c * log2_cost(c) - 870 : 0;
    }
    /* A symbol more than half of them takes a bit all the same. */
    if (top > all >> 1) return (all - top) * log2_cost(all - top) + top * log2_cost(top) + (all << 8) - less;
    return all * log2_cost(all) - less;
}

/* About what the symbols between two marks take as a block, in 1/256 bits. */
static cx_u32 weigh_block(const planner* P, cx_u32 a, cx_u32 b) {
    return weigh(P->rows[a], P->rows[b], COUNT_DIST) + weigh(P->rows[a] + COUNT_DIST, P->rows[b] + COUNT_DIST, 30) + 150 * 256;
}

/* Joins neighbours, what saves the most first, until joining saves nothing. next[m] is the mark
 * where the block that starts at mark m ends. */
static void cut_blocks(const planner* P, cx_u8* next) {
    cx_u32 alone[MARKS], joint[MARKS], last = P->marks - 1;
    for (cx_u32 m = 0; m < last; m++) {
        next[m] = (cx_u8)(m + 1);
        alone[m] = weigh_block(P, m, m + 1);
        if (m + 2 <= last) joint[m] = weigh_block(P, m, m + 2);
    }
    for (;;) {
        cx_u32 best = last, before_best = last, before = last;
        cx_i64 most = 0;
        for (cx_u32 at = 0; next[at] < last; before = at, at = next[at]) {
            cx_i64 gain = (cx_i64)alone[at] + alone[next[at]] - joint[at];
            if (gain >= most) best = at, before_best = before, most = gain;
        }
        if (best == last) return;
        cx_u32 end = next[next[best]];
        next[best] = (cx_u8)end;
        alone[best] = joint[best];
        if (end < last) joint[best] = weigh_block(P, best, next[end]);
        if (before_best < last) joint[before_best] = weigh_block(P, before_best, end);
    }
}

static void plan_mark(planner* P, cx_u32 at) {
    P->mark_sym[P->marks] = P->count, P->mark_at[P->marks] = at;
    memcpy(P->rows[P->marks++], P->seen, sizeof P->seen);
}

/* Writes the symbols from one mark to another as a block. */
static void plan_block(deflater* D, planner* P, cx_u32 a, cx_u32 b, int last) {
    const cx_u32 *x = P->rows[a], *y = P->rows[b];
    for (cx_u32 s = 0; s < 286; s++) D->lfreq[s] = y[s] - x[s];
    for (cx_u32 s = 0; s < 30; s++) D->dfreq[s] = y[COUNT_DIST + s] - x[COUNT_DIST + s];
    D->syms = P->syms + P->mark_sym[a], D->nsyms = P->mark_sym[b] - P->mark_sym[a];
    D->block = P->mark_at[a];
    flush_block(D, P->mark_at[b], last);
}

/* Writes the blocks up to `at`. But at the end, the last is kept, as it may not be all there, unless
 * it's most of the room. */
static __attribute__((noinline)) void plan_write(deflater* D, planner* P, cx_u32 at, int end) {
    cx_u8 next[MARKS];
    if (P->count > P->mark_sym[P->marks - 1] || P->marks == 1) plan_mark(P, at);
    cut_blocks(P, next);
    cx_u32 m = 0, last = P->marks - 1;
    while (next[m] < last) plan_block(D, P, m, next[m], 0), m = next[m];
    if (end || P->count - P->mark_sym[m] > ROOM / 2) plan_block(D, P, m, last, end), m = last;
    cx_u32 done = P->mark_sym[m];
    memmove(P->syms, P->syms + done, (P->count - done) * sizeof(cx_u32));
    P->count -= done;
    for (cx_u32 i = 0; m + i <= last; i++) {
        P->mark_sym[i] = P->mark_sym[m + i] - done, P->mark_at[i] = P->mark_at[m + i];
        if (m) memcpy(P->rows[i], P->rows[m + i], sizeof P->rows[i]);
    }
    P->marks = last - m + 1;
}

static void plan_start(planner* P) {
    memset(P->seen, 0, sizeof P->seen);
    P->count = P->marks = 0;
    plan_mark(P, 0);
}

static inline void plan_reserve(deflater* D, planner* P, cx_u32 at, cx_u32 apart) {
    if (ROOM - P->count < STRETCH + MAX_MATCH) plan_write(D, P, at, 0);
    else if (P->count - P->mark_sym[P->marks - 1] >= apart && P->marks < MARKS - 1) plan_mark(P, at);
}

/* Takes the steps from `at` to `stop`, and gives where the last one ends. `early` is for the first
 * parts, where a match may be with what's before the input in `P->early`. */
static inline __attribute__((always_inline)) cx_u32 plan_take(planner* P, const cx_u8* part, cx_u32 at, cx_u32 stop, cx_u32 from, cx_bool early) {
    cx_u32* const syms = P->syms;
    cx_u32* const seen = P->seen;
    cx_usize c = P->count, k = at;
    while (k < stop) {
        cx_u32 s = P->step[k], low = s & 511;
        cx_usize len = low < 256 ? 1 : low - 253;
        if (early && __builtin_expect((s >> 9 & 0x7fff) >= from + k, 0)) {
            /* The pad before the input matched: these are literals. */
            for (cx_usize j = 0; j < len; j++) syms[c++] = part[k + j], seen[part[k + j]]++;
            k += len;
            continue;
        }
        syms[c++] = s;
        seen[count_of[low]]++;
        seen[COUNT_DIST + ((s >> 24) - 1 & 31)]++;
        k += len;
    }
    P->count = (cx_u32)c;
    return (cx_u32)k;
}

static __attribute__((noinline)) cx_u32 plan_take_early(planner* P, const cx_u8* part, cx_u32 at, cx_u32 stop, cx_u32 from) { return plan_take(P, part, at, stop, from, 1); }
static __attribute__((noinline)) cx_u32 plan_take_late(planner* P, const cx_u8* part, cx_u32 at, cx_u32 stop) { return plan_take(P, part, at, stop, 0, 0); }

/* Whether more than 3 of a part's places, looked at every 15, have 3 bytes that came before. */
static int plan_worth(const cx_u8* part, const cx_u16* link, cx_u32 from) {
    cx_u32 found = 0;
    for (cx_u32 k = from ? 0 : 1; k < PART - 3; k += 15) {
        cx_u32 back = (from + k - 1 - link[k]) & 0xffff;
        if (back < 32768 && (load32(part + k) ^ load32(part + k - 1 - back)) << 8 == 0 && ++found > 3) return 1;
    }
    return 0;
}

static void deflate_planned(deflater* D, planner* P, cx_u32 level) {
    static const effort efforts[10] = {
        {0}, {3, 5, 0, 0, 8, 0, 8}, {3, 5, 0, 0, 8, 0, 8}, {3, 5, 0, 0, 8, 0, 8}, {3, 5, 0, 0, 8, 0, 8}, {3, 5, 0, 0, 8, 0, 8},
        {3, 5, 0, 0, 8, 0, 8}, {3, 5, 0, 0, 8, 4, 16}, {5, 6, 3, 4, 8, 4, 16}, {4, 6, 3, 4, 4, 8, 32},
    };
    const effort* e = &efforts[level];
    const cx_u8* in = D->in;
    const cx_u32 n = D->n, two = e->short_dear != 0;
    const cx_u32 bits = n <= 2048 ? 12 : n <= 4096 ? 13 : n <= 16384 ? 14 : n <= 65536 ? 15 : n <= 262144 ? 16 : 17;
    memset(P->head[0], 0, (cx_usize)2 << bits);
    if (two) memset(P->head[1], 0, (cx_usize)2 << bits);
    memset(P->learnt, 0, sizeof P->learnt);
    memset(P->early, 0xf7, PAD);
    cx_u32 most = n < WSIZE + PART + 8 ? n : WSIZE + PART + 8;
    if (n) memcpy(P->early + PAD, in, most);
    memset(P->early + PAD + most, 0xf7, 8);
    plan_start(P);
    plan_expect(P, in, n);
    cx_u32 at = 0, stop_link = n >= 8 ? n - 7 : 0;
    int dear = 1;
    cx_u32 row = 0;
    /* An input may be up to 4 GiB less a byte long, so nothing here goes past `n`. */
    for (cx_u32 from = 0, left = n; left; left = n - from) {
        const cx_u32 len = left < PART ? left : PART, end = from + len;
        const cx_bool early = from <= WSIZE;
        const cx_u8* part = early ? P->early + PAD + from : in + from;
        int was = dear;
        if (from % (4 * PART) == 2 * PART) dear = (from % (64 * PART) == 2 * PART && plan_doubt(P)) || literals_dear(P, was);
        for (cx_u32 f = dear == was ? from : from > WSIZE ? from - WSIZE : 0;; f += PART) {
            /* With another key, what came before is linked again. */
            if (stop_link <= f) break;
            cx_u32 to = stop_link - f < PART ? stop_link : f + PART;
            plan_link(P->link[0], P->head[0], in, f, to, dear ? e->key_dear : e->key_cheap, bits);
            if (two) plan_link(P->link[1], P->head[1], in, f, to, dear ? e->short_dear : e->short_cheap, bits);
            if (f == from) break;
        }
        for (cx_u32 i = stop_link > from ? stop_link : from; i < end; i++) P->link[0][i & (PLACES - 1)] = P->link[1][i & (PLACES - 1)] = 0;
        if (at >= end) {
            from = end;
            continue;
        }
        const cx_u16* link = P->link[0] + (from & (PLACES - 1));
        cx_bool planned = len < PART || plan_worth(part, P->link[two] + (from & (PLACES - 1)), from);
        if (planned) {
            plan_lay_out(link, from, len, P->lead[0], P->tag[0]);
            if (two) plan_lay_out(P->link[1] + (from & (PLACES - 1)), from, len, P->lead[1], P->tag[1]);
            plan_costs(P);
            cx_usize least = at > from ? at - from : 0;
            cx_u32 depth = 64;
            for (cx_u32 k = 61; k < len; k += 61)
                if (((from + k - link[k]) & 0xffff) > 128) {
                    depth = e->depth;
                    break;
                }
            if (from >= PART && len == PART && n - end >= 64) row = row_of(P, in, from, from / PART % 4 == 1 ? 800 : 200);
            if (row && from > row) plan_rows(P, part, in, n, from, len, least, e, depth, row);
            else if (!two) plan_one(P, part, in, n, from, len, least, e, depth);
            else if (e->whole == 8) plan_two(P, part, in, n, from, len, least, e, depth);
            else plan_all(P, part, in, n, from, len, least, e, depth);
        }
        while (at < end) {
            cx_u32 stop = end - at < STRETCH ? end : at + STRETCH;
            plan_reserve(D, P, at, APART);
            if (!planned) {
                for (; at < stop; at++) P->syms[P->count++] = in[at], P->seen[in[at]]++;
            } else if (early) {
                at = from + plan_take_early(P, part, at - from, stop - from, from);
            } else {
                at = from + plan_take_late(P, part, at - from, stop - from);
            }
        }
        if (end < n) plan_learn(P);
        from = end;
    }
    plan_write(D, P, n, 1);
}

/* --- level 1 ---
 * One table has the last place with each hash of a few bytes, and two places are looked up at a
 * time. What's kept is the place plus the hash's low bits, so the difference of two is a distance
 * only when the bytes are likely the same, and nothing else is read to find out. This is after
 * Blood's too. */
#define QUICK_APART 4096u

static inline cx_u32 quick_look(cx_u32* table, const cx_u8* in, cx_u32 at, cx_u64 factor, cx_u32 shift) {
    cx_u64 h = load64(in + at) * factor + at;
    cx_u32 was = table[h >> shift];
    table[h >> shift] = (cx_u32)h;
    return (cx_u32)h - was;
}

/* Takes what's from `at` on, until `stop` or past it, and gives where that ends. */
static __attribute__((noinline)) cx_u32 quick_take(planner* P, const cx_u8* in, cx_u32 n, cx_u32 at, cx_u32 stop, cx_u64 factor, cx_u32 shift, cx_u32* turns) {
    cx_u32 *const table = P->table, *const seen = P->seen, *s = P->syms + P->count, turn = 0;
    cx_u32 one = quick_look(table, in, at, factor, shift), two = quick_look(table, in, at + 1, factor, shift);
    while (at < stop) {
        turn++;
        cx_u32 three = quick_look(table, in, at + 2, factor, shift), four = quick_look(table, in, at + 3, factor, shift);
        cx_u32 more = one - 1 >= WSIZE, dist = __builtin_unpredictable(more) ? two : one, place = at + more;
        if (dist - 1 < WSIZE && dist <= place) {
            const cx_u8 *cur = in + place, *was = cur - dist;
            cx_u32 len, max = n - place < MAX_MATCH ? n - place : MAX_MATCH;
            if (max >= 16) {
                cx_u64 x = load64(cur) ^ load64(was), y = load64(cur + 8) ^ load64(was + 8);
                cx_u32 a = x ? (cx_u32)__builtin_ctzll(x) >> 3 : 8, b = y ? (cx_u32)__builtin_ctzll(y) >> 3 : 8;
                len = __builtin_unpredictable(a == 8) ? 8 + b : a;
                if (len == 16) len += match_len(was + 16, cur + 16, max - 16);
            } else {
                len = match_len(was, cur, max);
            }
            if (len >= MIN_MATCH) {
                cx_u32 dc = dist_code(dist);
                *s = in[at], seen[in[at]] += more, s += more;
                *s++ = (253 + len) | (dist - 1) << 9 | (dc + 1) << 24;
                seen[count_of[253 + len]]++, seen[COUNT_DIST + dc]++;
                at = place + len;
                if (at >= stop) break;
                quick_look(table, in, at - 2, factor, shift);
                one = quick_look(table, in, at, factor, shift), two = quick_look(table, in, at + 1, factor, shift);
                continue;
            }
        }
        s[0] = in[at], s[1] = in[at + 1], s += 2;
        seen[in[at]]++, seen[in[at + 1]]++;
        one = three, two = four, at += 2;
    }
    *turns += turn;
    P->count = (cx_u32)(s - P->syms);
    return at;
}

static void deflate_quick(deflater* D, planner* P) {
    const cx_u8* in = D->in;
    const cx_u32 n = D->n;
    cx_u32 bits = n <= 2048 ? 11 : n <= 8192 ? 13 : n <= 65536 ? 15 : 16, key = 5, at = 0, since = 0, turns = 0;
    memset(P->table, 0, (cx_usize)4 << bits);
    plan_start(P);
    while (n - at > 11) {
        if (at - since >= WSIZE) {
            /* Where symbols are many to the byte, a hash of fewer bytes finds more. */
            cx_u32 rate = (cx_u32)(turns * 256ull / (at - since)), was = key;
            key = rate > (key == 3 ? 82 : 82 + 16) ? 3 : rate > (key <= 4 ? 60 : 60 + 16) ? 4 : rate > (key <= 5 ? 42 : 42 + 14) ? 5 : rate > (key <= 6 ? 20u : 32u) ? 6 : 7;
            if (key != was)
                for (cx_u32 i = at - WSIZE; i < at; i += 4) quick_look(P->table, in, i, FACTOR(key), 64 - bits);
            since = at, turns = 0;
        }
        cx_u32 stop = n - at - 11 < STRETCH ? n - 11 : at + STRETCH;
        plan_reserve(D, P, at, QUICK_APART);
        at = quick_take(P, in, n, at, stop, FACTOR(key), 64 - bits, &turns);
    }
    plan_reserve(D, P, at, QUICK_APART);
    for (; at < n; at++) P->syms[P->count++] = in[at], P->seen[in[at]]++;
    plan_write(D, P, n, 1);
}

/* At most how many bytes deflating `n` bytes takes: stored blocks, which a block falls back to
 * when nothing else is shorter, plus the wrapper, plus 8 for the last 8-byte store. */
cx_usize cx_deflate_bound(cx_usize n, cx_u32 format) {
    cx_usize wrap = format == F_ZLIB ? 6 : format == F_GZIP ? 18 : 0;
    return n + 6 * (n / 65535 + 1) + 6 * (n / APART + 2) + wrap + 16;
}

/* Each thread that deflates keeps the planner for the next time. What a level doesn't use of it is
 * never touched. */
#ifdef __wasm__
/* Allocated when it's first needed, as a module that has it as a static has it from the start. */
static planner* wasm_def;
static planner* planner_get(void) {
    if (!wasm_def) {
        wasm_def = (planner*)cx_alloc(sizeof(planner));
        memset(wasm_def->costs, 0, sizeof wasm_def->costs);
    }
    return wasm_def;
}
#else
static _Thread_local planner* tls_def;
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

static planner* planner_get(void) {
    planner* tl = tls_def;
    if (tl) return tl;
    once(&tls_def_ready, tls_def_init);
    tl = (planner*)malloc(sizeof(planner));
    if (!tl) return NULL;
    memset(tl->costs, 0, sizeof tl->costs);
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
        /* With no memory for the thread's own, one for now, which stops the program if there's none
         * of that either. */
        planner *own = planner_get(), *P = own ? own : (planner*)cx_alloc(sizeof(planner));
        if (!own) memset(P->costs, 0, sizeof P->costs);
        if (level == 1) deflate_quick(&D, P);
        else deflate_planned(&D, P, level);
        if (!own) cx_free(P, sizeof(planner));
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
