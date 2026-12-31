/* Calx runtime data helpers: arenas and string/integer parsing.
 * Split out of calx_rt.c so core runtime units compile in parallel. */
#include "calx_rt.h"

#include <stddef.h>
#include <stdint.h>
#include <stdio.h>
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
#if defined(__SSE2__)
#include <emmintrin.h>
#elif defined(__aarch64__) || defined(_M_ARM64)
#include <arm_neon.h>
#endif

#include "calx_probe.h"

extern void cx_rt_panic_text(const char* s);
#define panic_text cx_rt_panic_text

static cx_usize utf8_put(cx_u8* p, cx_u32 c) {
    if (c < 0x80) { p[0] = (cx_u8)c; return 1; }
    if (c < 0x800) { p[0] = (cx_u8)(0xC0 | (c >> 6)); p[1] = (cx_u8)(0x80 | (c & 0x3F)); return 2; }
    if (c < 0x10000) { p[0] = (cx_u8)(0xE0 | (c >> 12)); p[1] = (cx_u8)(0x80 | ((c >> 6) & 0x3F)); p[2] = (cx_u8)(0x80 | (c & 0x3F)); return 3; }
    p[0] = (cx_u8)(0xF0 | (c >> 18)); p[1] = (cx_u8)(0x80 | ((c >> 12) & 0x3F)); p[2] = (cx_u8)(0x80 | ((c >> 6) & 0x3F)); p[3] = (cx_u8)(0x80 | (c & 0x3F)); return 4;
}

/* --- arenas (D114) --------------------------------------------------------------------------- */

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
#ifdef CX_DEBUG
    /* Nothing can see the memory now, so a compiler bug that let something keep it shows up. */
    memset(s->top, 0xA5, (cx_usize)(s->end - s->top));
#endif
}

cx_usize cx_arena_used(const cx_Arena* a) {
    const cx_arena_state* s = a->s;
    return s->chunk ? s->full + (cx_usize)(s->top - cx_arena_data(s->chunk)) : 0;
}

/* `bytes` from a new chunk, at least twice the size of the last: the newest has no room. */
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
    cx_usize pad = (cx_usize)(-(uintptr_t)s->top & (align - 1));
    cx_u8* q = s->top + pad;
    s->top = q + bytes;
    if (len) memcpy(q, ptr, len * size);
    return q;
}

__attribute__((noinline)) cx_u8* cx_string_grow_to(cx_u8* ptr, cx_usize* cap, cx_usize len, cx_usize extra) {
    if (extra > (cx_usize)-1 / 2 - len) cx_panic_capacity();
    cx_usize need = len + extra, old = *cap;
    if (old == 0) {
        /* Not owned yet: copy the literal's bytes into a buffer of its own. */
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
    if (at + n > *cap) ptr = cx_string_grow_to(ptr, cap, at, n);
    memcpy(ptr + at, b, n);
    *len = at + n;
    return ptr;
}

/* A copy owns its bytes, except that a literal's copy is the literal again. */
cx_String cx_copy_String(const cx_String* s) {
    if (s->cap == 0) return *s;
    cx_String r = {0, 0, 0};
    if (s->len == 0) return r;
    r.ptr = (cx_u8*)cx_alloc(s->len);
    cx_copy(r.ptr, s->ptr, s->len);
    r.len = r.cap = s->len;
    return r;
}

cx_String cx_string_from(cx_str s) {
    cx_String r = {0, 0, 0};
    cx_string_push_bytes(&r, s.ptr, s.len);
    return r;
}

/* A long key takes the string's buffer, cut to the text's length so the key knows its size, or a
 * copy of bytes the string doesn't own: a literal's, an interned string's or a view's (CLX-316). */
cx_skey cx_skey_long(cx_String s) {
    if ((cx_u64)s.len >> 56) cx_panic_capacity();
    cx_skey k;
    if ((cx_isize)s.cap > 0) {
        k.h.ptr = s.cap == s.len ? s.ptr : (cx_u8*)cx_realloc(s.ptr, s.cap, s.len);
    } else {
        k.h.ptr = (cx_u8*)cx_alloc(s.len);
        memcpy(k.h.ptr, s.ptr, s.len);
    }
    k.h.len = s.len;
    return k;
}

/* `s.interned()` (CLX-202): a string that shares one copy of its text with every other interned
 * string of that text, as a literal's string shares the literal. Its capacity is 0, so dropping it
 * frees nothing, a copy of it shares it, and a push copies the bytes first. The copies are never
 * freed, so only names are kept: up to INTERN_LONGEST bytes, INTERN_MOST of them and INTERN_BYTES
 * in all. Past those, it's an ordinary copy.
 *
 * Each name is kept in a chunk after a byte with its length, from malloc, since the chunks and the
 * table outlive the program's values and a debug build counts what's left of those. A table
 * behind a lock finds them, and
 * each thread keeps the last name it was given at each of INTERN_CACHE places, a fixed array so a
 * thread that ends leaves nothing behind. A parse that interns each tag takes the lock only for a
 * name it hasn't met. */
#define INTERN_LONGEST 64
#define INTERN_MOST 65536u
#define INTERN_BYTES ((cx_usize)1 << 20)
#define INTERN_CHUNK ((cx_usize)16384)
#define INTERN_CACHE 128u

static const cx_u8** intern_table; /* a power of two, at most half full, of the names' bytes */
static cx_usize intern_mask, intern_count, intern_bytes;
static cx_u8* intern_room;
static cx_usize intern_left;
static _Thread_local const cx_u8* intern_cache[INTERN_CACHE];
#ifdef _WIN32
static SRWLOCK intern_mutex = SRWLOCK_INIT;
#else
static pthread_mutex_t intern_mutex = PTHREAD_MUTEX_INITIALIZER;
#endif

static int intern_same(const cx_u8* p, cx_str s) { return p[-1] == s.len && cx_str_eq((cx_str){p, s.len}, s); }

/* The kept copy of `s`, hashed `h`, adding it if there's room, or 0. Called with the lock held. */
static const cx_u8* intern_find(cx_str s, cx_u64 h) {
    if (intern_table) {
        for (cx_usize i = (cx_usize)h & intern_mask;; i = (i + 1) & intern_mask) {
            const cx_u8* p = intern_table[i];
            if (!p) break;
            if (intern_same(p, s)) return p;
        }
    }
    if (intern_count >= INTERN_MOST || intern_bytes + s.len + 1 > INTERN_BYTES) return 0;
    if (!intern_table || (intern_count + 1) * 2 > intern_mask + 1) {
        cx_usize size = intern_table ? (intern_mask + 1) * 2 : 256;
        const cx_u8** t = (const cx_u8**)calloc(size, sizeof(*t));
        if (!t) return 0;
        for (cx_usize j = 0; intern_table && j <= intern_mask; j++) {
            const cx_u8* p = intern_table[j];
            if (!p) continue;
            cx_usize i = (cx_usize)cx_hash_bytes(p, p[-1]) & (size - 1);
            while (t[i]) i = (i + 1) & (size - 1);
            t[i] = p;
        }
        free((void*)intern_table);
        intern_table = t;
        intern_mask = size - 1;
    }
    if (intern_left < s.len + 1) {
        cx_u8* room = (cx_u8*)malloc(INTERN_CHUNK);
        if (!room) return 0;
        intern_room = room;
        intern_left = INTERN_CHUNK;
    }
    cx_u8* p = intern_room + 1;
    p[-1] = (cx_u8)s.len;
    memcpy(p, s.ptr, s.len);
    intern_room += s.len + 1;
    intern_left -= s.len + 1;
    intern_bytes += s.len + 1;
    cx_usize i = (cx_usize)h & intern_mask;
    while (intern_table[i]) i = (i + 1) & intern_mask;
    intern_table[i] = p;
    intern_count++;
    return p;
}

cx_String cx_string_interned(cx_str s) {
    if (s.len == 0 || s.len > INTERN_LONGEST) return cx_string_from(s);
    cx_u64 h = cx_hash_bytes(s.ptr, s.len);
    const cx_u8** slot = &intern_cache[(h >> 32) & (INTERN_CACHE - 1)];
    const cx_u8* p = *slot;
    if (!p || !intern_same(p, s)) {
#ifdef _WIN32
        AcquireSRWLockExclusive(&intern_mutex);
        p = intern_find(s, h);
        ReleaseSRWLockExclusive(&intern_mutex);
#else
        pthread_mutex_lock(&intern_mutex);
        p = intern_find(s, h);
        pthread_mutex_unlock(&intern_mutex);
#endif
        if (!p) return cx_string_from(s);
        *slot = p;
    }
    cx_String r = {(cx_u8*)p, s.len, 0};
    return r;
}

/* How many of the `n` bytes at `p` come before the first that's `limit` or more: 16 at a time
 * with SSE2, which every x86-64 has, or NEON, which every Arm64 has. NEON's largest byte across
 * the 16 says whether they're all below; only then are they narrowed to 4 bits a byte, as
 * cx_find2 does, to find which (CLX-281). std.unicode skips text that can't change with it. */
cx_usize cx_bytes_below(const cx_u8* p, cx_usize n, cx_u8 limit) {
    cx_usize i = 0;
    if (limit == 0) return 0;
#if defined(__SSE2__)
    __m128i top = _mm_set1_epi8((char)(limit - 1));
    while (n - i >= 16) {
        __m128i v = _mm_loadu_si128((const __m128i*)(p + i));
        int below = _mm_movemask_epi8(_mm_cmpeq_epi8(_mm_max_epu8(v, top), top));
        if (below != 0xFFFF) return i + (cx_usize)__builtin_ctz(~below & 0xFFFF);
        i += 16;
    }
#elif defined(__aarch64__) || defined(_M_ARM64)
    while (n - i >= 16) {
        uint8x16_t v = vld1q_u8(p + i);
        if (vmaxvq_u8(v) >= limit) {
            uint8x8_t at = vshrn_n_u16(vreinterpretq_u16_u8(vcgeq_u8(v, vdupq_n_u8(limit))), 4);
            return i + (cx_usize)(__builtin_ctzll(vget_lane_u64(vreinterpret_u64_u8(at), 0)) >> 2);
        }
        i += 16;
    }
#endif
    while (i < n && p[i] < limit) i++;
    return i;
}

cx_bool cx_utf8_valid(const cx_u8* p, cx_usize n) {
    cx_usize i = 0;
    while (i < n) {
        /* Eight ASCII bytes at a time, and after eight, 64 at a time while they last, as eight
         * words or'd together, which clang makes two AVX2 or four SSE2 loads and one test. Most
         * text read is ASCII, and eight bytes a step took 8% of reading and taking apart an
         * access log (CLX-309). Text that's mostly not ASCII only tries the eight. */
        if (n - i >= 8) {
            cx_u64 w;
            memcpy(&w, p + i, 8);
            if (!(w & 0x8080808080808080ull)) {
                i += 8;
                while (n - i >= 64) {
                    cx_u64 b[8];
                    memcpy(b, p + i, 64);
                    if ((b[0] | b[1] | b[2] | b[3] | b[4] | b[5] | b[6] | b[7]) & 0x8080808080808080ull) break;
                    i += 64;
                }
                continue;
            }
        }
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

/* Java's String.hashCode: h = 31 * h + c over the UTF-16 units, wrapping as an `int` does. Eight
 * ASCII bytes at a time fold via SWAR radix-31 pairs -> quads -> 32-bit hash in 1 load + 3 muls. */
cx_i32 cx_str_java_hash(cx_str s) {
    const cx_u8* p = s.ptr;
    cx_usize n = s.len, i = 0;
    cx_u32 h = 0;
    const cx_u32 p4 = 923521u, p8 = p4 * p4;
    while (i + 8 <= n) {
        cx_u64 w;
        __builtin_memcpy(&w, p + i, 8);
        if (__builtin_expect((w & 0x8080808080808080ull) != 0, 0)) break;
        cx_u64 e = w & 0x00FF00FF00FF00FFull;
        cx_u64 o = (w >> 8) & 0x00FF00FF00FF00FFull;
        cx_u64 pairs = (e << 5) - e + o;
        cx_u64 lo = pairs & 0x0000FFFF0000FFFFull;
        cx_u64 hi = (pairs >> 16) & 0x0000FFFF0000FFFFull;
        cx_u64 quads = lo * 961ull + hi;
        h = h * p8 + (cx_u32)quads * p4 + (cx_u32)(quads >> 32);
        i += 8;
    }
    while (i < n) {
        cx_u8 b = p[i];
        if (__builtin_expect(b < 0x80, 1)) {
            h = h * 31u + b;
            i++;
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

/* Java's String.length(): a unit for each rune, and two for one past U+FFFF, which is the one whose
 * first byte is 0xF0 or more. */
cx_usize cx_str_utf16_len(cx_str s) {
    cx_usize n = 0;
    for (cx_usize i = 0; i < s.len; i++) {
        cx_u8 b = s.ptr[i];
        n += (b & 0xC0) != 0x80;
        n += b >= 0xF0;
    }
    return n;
}

/* --- parsing ------------------------------------------------------------------------------- */

/* The digits after an optional sign, up to `limit`. */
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

/* The digits in base `radix`, from 2 to 36, after an optional sign, up to `limit`: `0` to `9`,
 * then letters in either case, as Java's `Character.digit` takes ASCII. */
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

void cx_panic_radix(cx_u32 radix, const char* at) {
    char text[64];
    cx_panic_begin(at);
    snprintf(text, sizeof text, "a radix is from 2 to 36, not %u", (unsigned)radix);
    panic_text(text);
    cx_panic_end();
}

cx_bool cx_str_contains(cx_str hay, cx_str needle) { return cx_str_find(hay, needle) != CX_NOT_FOUND; }

/* How often a byte turns up in text, roughly, from 0 for the rarest: spaces and lowercase letters
 * most, in English's order, then line ends and common punctuation, digits, capitals, bytes of
 * UTF-8, other punctuation, and control bytes least. */
static int byte_commonness(cx_u8 b) {
    /* a to z, 250 for `e` down by 3 a place in "etaoinsrhldcumfpgwybvkxjqz". */
    static const cx_u8 letters[26] = {244, 193, 217, 220, 250, 208, 202, 226, 238, 181, 187, 223, 211,
                                      235, 241, 205, 178, 229, 232, 247, 214, 190, 199, 184, 196, 175};
    if (b == ' ') return 255;
    if (b >= 'a' && b <= 'z') return letters[b - 'a'];
    if (b == '\n' || b == '.' || b == ',') return 170;
    if (b >= '0' && b <= '9') return 150 - (b - '0');
    if (b >= 'A' && b <= 'Z') return 120;
    if (b == '\t' || b == '\r') return 110;
    if (b >= 0x80) return b >= 0xC0 ? 90 : 100;
    if (b < 0x20 || b == 0x7F) return 5;
    return 80;
}

/* Where `needle` first is in the `len` bytes at `hay`. See `cx_bytes_find_rare`. */
cx_usize cx_bytes_find(const cx_u8* hay, cx_usize len, const cx_u8* needle, cx_usize n) {
    return cx_bytes_find_rare(hay, len, needle, n, cx_bytes_rare(needle, n));
}

/* Which two of the `n` bytes at `needle` are likely the rarest in text, for `cx_bytes_find_rare`:
 * the rarest's place, and the next's shifted up 16 bits, both among the first 65536. */
cx_usize cx_bytes_rare(const cx_u8* needle, cx_usize n) {
    cx_usize m = n < 65536 ? n : 65536;
    cx_usize k1 = 0, k2 = 0;
    int b1 = 1000, b2 = 1000;
    for (cx_usize i = 0; i < m; i++) {
        int c = byte_commonness(needle[i]);
        if (c < b1) {
            k2 = k1;
            b2 = b1;
            k1 = i;
            b1 = c;
        } else if (c < b2) {
            k2 = i;
            b2 = c;
        }
    }
    if (m > 1 && k2 == k1) k2 = k1 == 0 ? 1 : 0;
    return k1 | (k2 << 16);
}

/* Whether the `n` bytes at `s` are the needle's. Up to 16 are compared as two numbers that overlap,
 * which beats calling `memcmp` for the few bytes there are. */
static inline int bytes_same(const cx_u8* s, const cx_u8* needle, cx_usize n) {
    if (n > 16) return memcmp(s, needle, n) == 0;
    if (n >= 8) {
        cx_u64 a, b, c, d;
        memcpy(&a, s, 8), memcpy(&b, needle, 8);
        memcpy(&c, s + n - 8, 8), memcpy(&d, needle + n - 8, 8);
        return ((a ^ b) | (c ^ d)) == 0;
    }
    if (n >= 4) {
        cx_u32 a, b, c, d;
        memcpy(&a, s, 4), memcpy(&b, needle, 4);
        memcpy(&c, s + n - 4, 4), memcpy(&d, needle + n - 4, 4);
        return ((a ^ b) | (c ^ d)) == 0;
    }
    for (cx_usize j = 0; j < n; j++)
        if (s[j] != needle[j]) return 0;
    return 1;
}

/* `cx_bytes_find`, given what `cx_bytes_rare` says of the needle, for a search that looks for the
 * same needle again and again. With SIMD, each step tests 32 places the needle could start, or
 * 16, for both of its rarest bytes at once, and only where both are there is the rest compared:
 * that's rarely, even when each byte alone is common. Without it, `memchr` finds the rarest.
 *
 * FIND_MASK gives a step's comparison as a mask, of type find_m, with one bit for each byte that
 * matched; FIND_AT is the first one's place in the step, and FIND_ALL the mask of every byte. x86
 * has a bit a byte. Arm64 has no such instruction, so NEON narrows each 16 bits to 8, leaving four
 * bits a byte, of which the mask keeps the top one (CLX-281). */
#if defined(__AVX2__)
typedef char find_v __attribute__((vector_size(32), aligned(1)));
typedef cx_u32 find_m;
#define FIND_STEP 32
#define FIND_MASK(v) ((cx_u32)__builtin_ia32_pmovmskb256(v))
#define FIND_AT(m) ((cx_usize)__builtin_ctz(m))
#define FIND_ALL 0xFFFFFFFFu
#elif defined(__SSE2__)
typedef char find_v __attribute__((vector_size(16), aligned(1)));
typedef cx_u32 find_m;
#define FIND_STEP 16
#define FIND_MASK(v) ((cx_u32)__builtin_ia32_pmovmskb128(v))
#define FIND_AT(m) ((cx_usize)__builtin_ctz(m))
#define FIND_ALL 0xFFFFu
#elif defined(__aarch64__) || defined(_M_ARM64)
typedef char find_v __attribute__((vector_size(16), aligned(1)));
typedef cx_u64 find_m;
#define FIND_STEP 16
static inline find_m find_mask_neon(find_v v) {
    uint8x8_t nibbles = vshrn_n_u16(vreinterpretq_u16_u8((uint8x16_t)v), 4);
    return vget_lane_u64(vreinterpret_u64_u8(nibbles), 0) & 0x8888888888888888ull;
}
#define FIND_MASK(v) find_mask_neon(v)
#define FIND_AT(m) ((cx_usize)(__builtin_ctzll(m) >> 2))
#define FIND_ALL 0x8888888888888888ull
#endif
#if defined(FIND_STEP)
static inline find_v find_pair(const cx_u8* p, cx_usize k1, cx_usize k2, cx_u8 c1, cx_u8 c2) {
    find_v a = *(const find_v*)(p + k1);
    find_v b = *(const find_v*)(p + k2);
    return (a == (char)c1) & (b == (char)c2);
}
#endif
/* Where the first byte from `p` that's `a` or `b` is, or `end`. Four steps at a time once there's
 * none in the first. One byte alone is `memchr`'s, but not on Windows, whose `memchr` tests 16 bytes
 * at a time. */
static cx_usize find_either(const cx_u8* hay, cx_usize p, cx_usize end, cx_u8 a, cx_u8 b) {
#if !defined(_WIN32)
    if (a == b) {
        const cx_u8* q = p < end ? (const cx_u8*)memchr(hay + p, a, (size_t)(end - p)) : 0;
        return q ? (cx_usize)(q - hay) : end;
    }
#endif
#if defined(FIND_STEP)
    if (end - p >= FIND_STEP) {
        find_v w = *(const find_v*)(hay + p);
        find_m m = FIND_MASK((w == (char)a) | (w == (char)b));
        if (m) return p + FIND_AT(m);
        p += FIND_STEP;
        while (end - p >= 4 * FIND_STEP) {
            find_v v[4], any = {0};
            for (int i = 0; i < 4; i++) {
                w = *(const find_v*)(hay + p + i * FIND_STEP);
                v[i] = (w == (char)a) | (w == (char)b);
                any |= v[i];
            }
            if (FIND_MASK(any)) {
                for (int i = 0;; i++) {
                    m = FIND_MASK(v[i]);
                    if (m) return p + i * FIND_STEP + FIND_AT(m);
                }
            }
            p += 4 * FIND_STEP;
        }
        while (end - p >= FIND_STEP) {
            w = *(const find_v*)(hay + p);
            m = FIND_MASK((w == (char)a) | (w == (char)b));
            if (m) return p + FIND_AT(m);
            p += FIND_STEP;
        }
    }
#endif
    while (p < end && hay[p] != a && hay[p] != b) p++;
    return p;
}
cx_usize cx_bytes_find_rare(const cx_u8* hay, cx_usize len, const cx_u8* needle, cx_usize n, cx_usize k) {
    if (n == 0) return 0;
    if (n > len) return CX_NOT_FOUND;
    if (n == 1) {
        cx_usize q = find_either(hay, 0, len, needle[0], needle[0]);
        return q < len ? q : CX_NOT_FOUND;
    }
    cx_usize k1 = k & 0xFFFF, k2 = (k >> 16) & 0xFFFF;
    cx_u8 c1 = needle[k1], c2 = needle[k2];
    cx_usize last = len - n;  // the last place the needle can start
    cx_usize p = 0;
#if defined(FIND_STEP)
    /* Each step's loads end at p + k + FIND_STEP - 1, which is inside the text while the starts it
     * tests, up to p + FIND_STEP - 1, are no later than `last`. */
    /* On a long search with no candidate in the first step, four steps go by with one mask, and
     * only where one has a candidate are they looked at, each in its order. */
    if (last >= 5 * FIND_STEP - 1 && !FIND_MASK(find_pair(hay, k1, k2, c1, c2))) {
        p = FIND_STEP;
        while (p <= last && last - p >= 4 * FIND_STEP - 1) {
            const cx_u8* q = hay + p;
            find_v v[4];
            for (int i = 0; i < 4; i++) v[i] = find_pair(q + i * FIND_STEP, k1, k2, c1, c2);
            if (__builtin_expect(FIND_MASK((v[0] | v[1]) | (v[2] | v[3])) != 0, 0)) {
                for (int i = 0; i < 4; i++) {
                    for (find_m m = FIND_MASK(v[i]); m; m &= m - 1) {
                        const cx_u8* s = q + i * FIND_STEP + FIND_AT(m);
                        if (bytes_same(s, needle, n)) return (cx_usize)(s - hay);
                    }
                }
            }
            p += 4 * FIND_STEP;
        }
    }
    while (p <= last && last - p >= FIND_STEP - 1) {
        find_m m = FIND_MASK(find_pair(hay + p, k1, k2, c1, c2));
        while (m) {
            cx_usize j = p + FIND_AT(m);
            if (bytes_same(hay + j, needle, n)) return j;
            m &= m - 1;
        }
        p += FIND_STEP;
    }
    for (; p <= last; p++) {
        if (hay[p + k1] == c1 && hay[p + k2] == c2 && bytes_same(hay + p, needle, n)) return p;
    }
    return CX_NOT_FOUND;
#else
    const cx_u8* q = hay + k1;
    const cx_u8* stop = hay + last + k1 + 1;  // past the last place the rarest byte can be
    while (q < stop) {
        q = (const cx_u8*)memchr(q, c1, (size_t)(stop - q));
        if (!q) return CX_NOT_FOUND;
        const cx_u8* s = q - k1;
        if (s[k2] == c2 && bytes_same(s, needle, n)) return (cx_usize)(s - hay);
        q++;
    }
    return CX_NOT_FOUND;
#endif
}
cx_usize cx_str_find(cx_str hay, cx_str needle) { return cx_bytes_find(hay.ptr, hay.len, needle.ptr, needle.len); }

/* For std.regex: the first byte from `from` that a match can start with, or `len` if there's none.
 * `set` has a nonzero entry for each of them, `count` of them, and with three or fewer, `bytes`
 * holds them, one a byte. One is found by `find_either`; two or three by testing many bytes at once
 * for any of them, 32 or 16 with SIMD and 8 without, then looking at those one by one only when
 * one is there; more by the table, a byte at a time. */
#define RX_ONES 0x0101010101010101ull
#define RX_HIGHS 0x8080808080808080ull
#define RX_HAS_ZERO(v) (((v) - RX_ONES) & ~(v) & RX_HIGHS)
cx_usize cx_rx_skip(const cx_u8* hay, cx_usize len, cx_usize from, const cx_u8* set, cx_u32 count, cx_u32 bytes) {
    const cx_u8* p = hay + from;
    const cx_u8* end = hay + len;
    if (count == 1) {
        return find_either(hay, from, len, (cx_u8)bytes, (cx_u8)bytes);
    }
    if (count == 2 || count == 3) {
#if defined(FIND_STEP)
        char ca = (char)(bytes & 0xFF);
        char cb = (char)((bytes >> 8) & 0xFF);
        char cc = (char)(count == 3 ? (bytes >> 16) & 0xFF : (bytes >> 8) & 0xFF);
        while (end - p >= FIND_STEP) {
            find_v w = *(const find_v*)p;
            if (FIND_MASK((w == ca) | (w == cb) | (w == cc))) break;
            p += FIND_STEP;
        }
#endif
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

/* For std.regex: the first place from `from` where one of `count` strings, 1 to 8, of `k` bytes, 2 to 8,
 * back to back in `grams`, starts, or `len` if there's none (CLX-297). Every match of a pattern
 * such as `agggtaaa|tttaccct` or `[cgt]gggtaaa|tttaccc[acg]` starts with one of a few of them,
 * where its first bytes alone start nearly every place in DNA. With SIMD each step tests 32 or 16
 * places for their first `f` bytes, up to 4, all at once: the text is loaded at each of those
 * offsets once, and each string's bytes compared with the loads. Only where one passes is the
 * whole of each compared, so the search goes back to the regex only where one is: in DNA, 4 bytes
 * of one of four strings pass at one place in 64. */
/* Whether one of the strings is at `at`, where `k` bytes are there to read: the bytes as one
 * little-endian number, compared with each string's, a load and a compare each. */
static inline int rx_gram_at(const cx_u8* at, const cx_u8* end, const cx_u64* nums, cx_u32 count, cx_u32 k, cx_u64 mask) {
    cx_u64 x = 0;
    if (end - at >= 8) memcpy(&x, at, 8);
    else
        for (cx_u32 j = 0; j < k; j++) x |= (cx_u64)at[j] << (8 * j);
    x &= mask;
    int hit = 0;
    for (cx_u32 s = 0; s < count; s++) hit |= x == nums[s];
    return hit;
}

static inline __attribute__((always_inline)) cx_usize rx_grams_f(const cx_u8* hay, cx_usize len, cx_usize from, const cx_u8* grams, cx_u32 count, cx_u32 k, const cx_u32 f) {
    cx_usize last = len - k;  // the last place one can start
    cx_usize p = from;
    const cx_u8* end = hay + len;
    cx_u64 nums[8];
    cx_u64 mask = k >= 8 ? ~(cx_u64)0 : ((cx_u64)1 << (8 * k)) - 1;
    if (count > 8) count = 8;
    for (cx_u32 s = 0; s < count; s++) {
        nums[s] = 0;
        for (cx_u32 j = 0; j < k; j++) nums[s] |= (cx_u64)grams[(cx_usize)s * k + j] << (8 * j);
    }
#if defined(FIND_STEP)
    /* The strings' first `f` bytes, each different start once, a byte in every lane, made before
     * the loop rather than at each step. */
    find_v want[8][4];
    cx_u32 starts = 0;
    for (cx_u32 s = 0; s < count && s < 8; s++) {
        const cx_u8* g = grams + (cx_usize)s * k;
        int seen = 0;
        for (cx_u32 t = 0; t < s; t++) seen |= memcmp(grams + (cx_usize)t * k, g, f) == 0;
        if (seen) continue;
        for (cx_u32 j = 0; j < f; j++) memset(&want[starts][j], g[j], sizeof want[starts][j]);
        starts++;
    }
    /* Each step's loads end at p + f - 1 + FIND_STEP - 1, and the whole strings it compares at
     * p + FIND_STEP - 1 + k - 1 at most, inside the text while the places it tests, up to
     * p + FIND_STEP - 1, are no later than `last`. */
    while (p <= last && last - p >= FIND_STEP - 1) {
        find_v w[4];
        for (cx_u32 j = 0; j < f; j++) w[j] = *(const find_v*)(hay + p + j);
        find_v any = {0};  // all clear
        for (cx_u32 s = 0; s < starts; s++) {
            find_v m = w[0] == want[s][0];
            for (cx_u32 j = 1; j < f; j++) m &= w[j] == want[s][j];
            any |= m;
        }
        find_m hit = FIND_MASK(any);
        while (hit) {
            cx_usize at = p + FIND_AT(hit);
            if (k == f || rx_gram_at(hay + at, end, nums, count, k, mask)) return at;
            hit &= hit - 1;
        }
        p += FIND_STEP;
    }
#endif
    for (; p <= last; p++) {
        if (rx_gram_at(hay + p, end, nums, count, k, mask)) return p;
    }
    return len;
}

cx_usize cx_rx_find_grams(const cx_u8* hay, cx_usize len, cx_usize from, const cx_u8* grams, cx_u32 count, cx_u32 k) {
    if (len < k || from > len - k) return len;
    switch (k) {
    case 2: return rx_grams_f(hay, len, from, grams, count, 2, 2);
    case 3: return rx_grams_f(hay, len, from, grams, count, 3, 3);
    default: return rx_grams_f(hay, len, from, grams, count, k, 4);
    }
}

/* For std.regex: the first place from `from` where a match of a pattern such as `(?i)get|post` or
 * ` [45][0-9]{2} ` can start, by its first `k & 255` bytes, 2 to 8, or `len` if there's none. The ways
 * a match can start are in 8 groups or fewer, a bit each, and each group has a set of bytes for each
 * of the places. `tables` has 32 bytes for a place: for each low half of a byte the groups with a
 * byte like that there, then for each high half. A byte can be in a group's set only where both have
 * the group's bit, so a place that passes at every byte is one a match may start at, and the regex
 * looks there. A shuffle looks up 32 or 16 bytes at once, as in Hyperscan's Teddy. Two of the
 * places are looked up everywhere, those that rule out the most, which are in bits 8 and 12 up of
 * `k`, and the rest only where those two pass.
 *
 * Where each of three groups or fewer has one letter, or one in either case, at both of those
 * places, comparing is cheaper than looking up. Then bits 16 up of `k` count the groups, and past
 * `tables` are 4 bytes for each: for either place, the bits to set in a byte first, the 0x20 that
 * makes a letter small or none, and what it's then equal to. */
static inline int rx_sets_at(const cx_u8* at, const cx_u8* tables, cx_u32 k) {
    cx_u8 m = 0xFF;
    for (cx_u32 j = 0; j < k && m; j++) m &= tables[32 * j + (at[j] & 15)] & tables[32 * j + 16 + (at[j] >> 4)];
    return m != 0;
}
#if defined(__AVX2__)
#define RX_LOOKUP(t, i) ((rx_sets_v)__builtin_ia32_pshufb256((rx_sets_c)(t), (rx_sets_c)(i)))
#elif defined(__SSSE3__)
#define RX_LOOKUP(t, i) ((rx_sets_v)__builtin_ia32_pshufb128((rx_sets_c)(t), (rx_sets_c)(i)))
#elif defined(__aarch64__) || defined(_M_ARM64)
#define RX_LOOKUP(t, i) ((rx_sets_v)vqtbl1q_u8((uint8x16_t)(t), (uint8x16_t)(i)))
#endif
#if defined(RX_LOOKUP)
typedef cx_u8 rx_sets_v __attribute__((vector_size(FIND_STEP), aligned(1)));
typedef char rx_sets_c __attribute__((vector_size(FIND_STEP))); /* what the builtins take */
#endif
cx_usize cx_rx_find_sets(const cx_u8* hay, cx_usize len, cx_usize from, const cx_u8* tables, cx_u32 k) {
    cx_u32 one = k >> 8 & 15, two = k >> 12 & 15, letters = k >> 16;
    k &= 255;
    if (len < k || from > len - k) return len;
    cx_usize last = len - k;  // the last place one can start
    cx_usize p = from;
#if defined(RX_LOOKUP)
    if (letters) {
        const cx_u8* each = tables + 32 * k;
#define RX_LETTERS(q)                                                                                      \
    ({                                                                                                     \
        find_v a = *(const find_v*)((q) + one), b = *(const find_v*)((q) + two);                           \
        find_v any = ((a | (char)each[0]) == (char)each[1]) & ((b | (char)each[2]) == (char)each[3]);      \
        if (letters > 1) any |= ((a | (char)each[4]) == (char)each[5]) & ((b | (char)each[6]) == (char)each[7]);   \
        if (letters > 2) any |= ((a | (char)each[8]) == (char)each[9]) & ((b | (char)each[10]) == (char)each[11]); \
        any;                                                                                               \
    })
        while (p <= last && last - p >= FIND_STEP - 1) {
            for (find_m hit = FIND_MASK(RX_LETTERS(hay + p)); hit; hit &= hit - 1) {
                cx_usize at = p + FIND_AT(hit);
                if (rx_sets_at(hay + at, tables, k)) return at;
            }
            p += FIND_STEP;
            while (p <= last && last - p >= 4 * FIND_STEP - 1) {
                find_v v[4];
                for (int i = 0; i < 4; i++) v[i] = RX_LETTERS(hay + p + i * FIND_STEP);
                if (FIND_MASK((v[0] | v[1]) | (v[2] | v[3]))) break;
                p += 4 * FIND_STEP;
            }
        }
#undef RX_LETTERS
    }
    rx_sets_v lo1, hi1, lo2, hi2;
    for (cx_u32 at = 0; at < FIND_STEP; at += 16) {
        memcpy((cx_u8*)&lo1 + at, tables + 32 * one, 16);
        memcpy((cx_u8*)&hi1 + at, tables + 32 * one + 16, 16);
        memcpy((cx_u8*)&lo2 + at, tables + 32 * two, 16);
        memcpy((cx_u8*)&hi2 + at, tables + 32 * two + 16, 16);
    }
#define RX_BOTH(q)                                                                                             \
    ({                                                                                                         \
        rx_sets_v a = *(const rx_sets_v*)((q) + one), b = *(const rx_sets_v*)((q) + two);                      \
        RX_LOOKUP(lo1, a & 15) & RX_LOOKUP(hi1, a >> 4) & RX_LOOKUP(lo2, b & 15) & RX_LOOKUP(hi2, b >> 4);     \
    })
    /* A step's loads end at p + k - 1 + FIND_STEP - 1, inside the text while the places it tests, up
     * to p + FIND_STEP - 1, are no later than `last`. */
    while (p <= last && last - p >= FIND_STEP - 1) {
        find_m hit = FIND_MASK((find_v)(RX_BOTH(hay + p) != 0));
        while (hit) {
            cx_usize at = p + FIND_AT(hit);
            if (k == 2 || rx_sets_at(hay + at, tables, k)) return at;
            hit &= hit - 1;
        }
        p += FIND_STEP;
        while (p <= last && last - p >= 2 * FIND_STEP - 1) {
            if (FIND_MASK((find_v)((RX_BOTH(hay + p) | RX_BOTH(hay + p + FIND_STEP)) != 0))) break;
            p += 2 * FIND_STEP;
        }
    }
    /* What's left goes in one more step, back over places that didn't pass before. */
    if (p <= last && last + 1 >= FIND_STEP && last + 1 - FIND_STEP >= from) {
        p = last + 1 - FIND_STEP;
        for (find_m hit = FIND_MASK((find_v)(RX_BOTH(hay + p) != 0)); hit; hit &= hit - 1) {
            cx_usize at = p + FIND_AT(hit);
            if (rx_sets_at(hay + at, tables, k)) return at;
        }
        return len;
    }
#undef RX_BOTH
#endif
    for (; p <= last; p++) {
        if (rx_sets_at(hay + p, tables, k)) return p;
    }
    return len;
}

/* Whether `cx_rx_find_sets` has a shuffle to test many places at once with, which plain x86-64
 * doesn't: a byte at a time it's no faster than the regex. */
cx_u32 cx_rx_sets_fast(void) {
#if defined(RX_LOOKUP)
    return 1;
#else
    return 0;
#endif
}

/* For std.csv: the first byte from `from` that's `a`, `b` or `c`, or `len`, which ends a field
 * without quotes at the delimiter or a line break (CLX-188). A field is short, so the first step
 * mostly decides it: 16 or 32 bytes compared at once, the place taken from the mask, with no byte
 * loop after it. Only the last few bytes of the text go a byte at a time. */
cx_usize cx_bytes_find3(const cx_u8* hay, cx_usize len, cx_usize from, cx_u8 a, cx_u8 b, cx_u8 c) {
    const cx_u8* p = hay + from;
    const cx_u8* end = hay + len;
#if defined(FIND_STEP)
    while (end - p >= FIND_STEP) {
        find_v w = *(const find_v*)p;
        find_m m = FIND_MASK((w == (char)a) | (w == (char)b) | (w == (char)c));
        if (m) return (cx_usize)(p - hay) + FIND_AT(m);
        p += FIND_STEP;
    }
#endif
    while (p < end && *p != a && *p != b && *p != c) p++;
    return (cx_usize)(p - hay);
}

#if defined(FIND_STEP)
/* A bit per byte on x86 and the high bit of each nibble on NEON, matching FIND_MASK. */
enum { CSV_STRIDE = sizeof(find_m) == 8 ? 4 : 1, CSV_STEP = 64 / CSV_STRIDE, CSV_PLAIN = 2048 };

static inline __attribute__((always_inline)) cx_u64 csv_mask(const cx_u8* p, cx_u8 c) {
    cx_u64 mask = 0;
    for (unsigned i = 0; i < CSV_STEP; i += FIND_STEP) {
        find_v bytes;
        __builtin_memcpy(&bytes, p + i, FIND_STEP);
        mask |= (cx_u64)FIND_MASK(bytes == (char)c) << (i * CSV_STRIDE);
    }
    return mask;
}
#endif

cx_usize cx_csv_count_rows(const cx_u8* data, cx_usize len, cx_u8 d) {
    cx_csv_scan s = {0, 0, 1, 0};
    cx_usize at = 0;
#if defined(FIND_STEP)
    const cx_u64 first = (cx_u64)1 << (CSV_STRIDE - 1);
    /* Until a quote comes, a row ends at each line break: counted alone, in bytes that add up. */
    for (; len - at >= CSV_PLAIN; at += CSV_PLAIN) {
        const cx_u8* p = data + at;
        find_v rows = {0}, other = {0};
        for (unsigned i = 0; i < CSV_PLAIN; i += FIND_STEP) {
            find_v v;
            __builtin_memcpy(&v, p + i, FIND_STEP);
            rows -= v == '\n';
            other |= (v == '"') | (v == '\r');
        }
        if (FIND_MASK(other)) break;
        cx_u8 each[FIND_STEP];
        __builtin_memcpy(each, &rows, FIND_STEP);
        for (unsigned i = 0; i < FIND_STEP; i++) s.rows += each[i];
        s.can_quote = p[CSV_PLAIN - 1] == '\n' || p[CSV_PLAIN - 1] == d;
    }
    for (; len - at >= CSV_STEP; at += CSV_STEP) {
        const cx_u8* p = data + at;
        cx_u64 q = csv_mask(p, '"'), cr = csv_mask(p, '\r'), lf = csv_mask(p, '\n');
        cx_u64 ends = cr | (lf & ~((cr << CSV_STRIDE) | (s.cr ? first : 0)));
        if (q) {
            /* First assume every quote toggles quoting. Its inclusive parity gives the mask
             * of quoted bytes and the state after the last byte. */
            cx_u64 inside = q;
            if (CSV_STRIDE == 1) {
                inside ^= inside << 1;
                inside ^= inside << 2;
            }
            inside ^= inside << 4;
            inside ^= inside << 8;
            inside ^= inside << 16;
            inside ^= inside << 32;
            if (s.quoted) inside = ~inside;

            /* A bare quote is literal. The first such quote in this block is a proposed
             * opening after ordinary text. Reprocess just this block with the exact rules. */
            cx_u64 before = q | cr | lf | csv_mask(p, d);
            cx_u64 allowed = (before << CSV_STRIDE) | (s.can_quote ? first : 0);
            if (__builtin_expect((q & inside & ~allowed) != 0, 0)) {
                cx_csv_scalar(&s, data, at, at + CSV_STEP, d);
                continue;
            }
            ends &= ~inside;
            s.quoted = (int)(inside >> 63);
            s.can_quote = (int)(before >> 63);
        } else {
            if (s.quoted) ends = 0;
            s.can_quote = (int)((cr | lf) >> 63) | (p[CSV_STEP - 1] == d);
        }
        s.rows += (cx_usize)__builtin_popcountll(ends);
        s.cr = (int)(cr >> 63);
    }
#endif
    cx_csv_scalar(&s, data, at, len, d);
    return cx_csv_finish(s, data, len);
}

/* For std.html's `escape`: the same for five bytes, `&`, `<`, `>`, `"` and `'` (CLX-188). */
cx_usize cx_bytes_find5(const cx_u8* hay, cx_usize len, cx_usize from, cx_u8 a, cx_u8 b, cx_u8 c, cx_u8 d, cx_u8 e) {
    const cx_u8* p = hay + from;
    const cx_u8* end = hay + len;
#if defined(FIND_STEP)
    while (end - p >= FIND_STEP) {
        find_v w = *(const find_v*)p;
        find_m m = FIND_MASK((w == (char)a) | (w == (char)b) | (w == (char)c) | (w == (char)d) | (w == (char)e));
        if (m) return (cx_usize)(p - hay) + FIND_AT(m);
        p += FIND_STEP;
    }
#endif
    while (p < end && *p != a && *p != b && *p != c && *p != d && *p != e) p++;
    return (cx_usize)(p - hay);
}

/* For std.textwrap: the first byte from `from` that could start a line break as Python's
 * `splitlines` breaks lines, or `len`: a control below 0x1F, or 0xC2 or 0xE2, which lead U+0085 and
 * U+2028 and U+2029. Each is ASCII or a lead byte, so it's always where a rune starts. */
cx_usize cx_bytes_find_break(const cx_u8* hay, cx_usize len, cx_usize from) {
    const cx_u8* p = hay + from;
    const cx_u8* end = hay + len;
#if defined(FIND_STEP)
    while (end - p >= FIND_STEP) {
        find_v w = *(const find_v*)p;
        find_m m = FIND_MASK(((w > (char)-1) & (w < (char)0x1F)) | (w == (char)0xC2) | (w == (char)0xE2));
        if (m) return (cx_usize)(p - hay) + FIND_AT(m);
        p += FIND_STEP;
    }
#endif
    while (p < end && *p >= 0x1F && *p != 0xC2 && *p != 0xE2) p++;
    return (cx_usize)(p - hay);
}

/* For std.unicode's quick check: the first byte from `from`, a rune's start, that leads a rune
 * other than these, or `len`: a byte below `low`, and with `kinds` 1, 2 and 4 the three-byte runes
 * of CJK's ideographs, U+4E00 to U+9FFF; Hangul's syllables, U+AC00 to U+D7FF; and Latin Extended
 * Additional, U+1E00 to U+1EFF, which Vietnamese is written in. std.unicode passes the ones its
 * tables say are starters certainly in the form. Continuation bytes are passed over one by one,
 * after their lead, so what's returned is always a lead byte, where a rune starts. Each step
 * tests a lead with the byte after it, so it reads one byte past the step. */
cx_usize cx_bytes_skip_starters(const cx_u8* hay, cx_usize len, cx_usize from, cx_u8 low, cx_u8 kinds) {
    const cx_u8* p = hay + from;
    const cx_u8* end = hay + len;
#if defined(FIND_STEP)
    typedef cx_u8 skip_u __attribute__((vector_size(FIND_STEP), aligned(1)));
    find_m all = FIND_ALL;
    while (end - p >= FIND_STEP + 1) {
        skip_u w = *(const skip_u*)p;
        find_v ok = (find_v)(w < low);
        /* A step of only bytes below `low`, as ASCII text is, needs nothing more. */
        if ((FIND_MASK(ok) & all) != all) {
            skip_u x = *(const skip_u*)(p + 1);
            ok |= (find_v)((w & 0xC0) == 0x80);
            if (kinds & 1) ok |= (find_v)(((w >= 0xE5) & (w <= 0xE9)) | ((w == 0xE4) & (x >= 0xB8)));
            if (kinds & 2) ok |= (find_v)(((w >= 0xEB) & (w <= 0xED)) | ((w == 0xEA) & (x >= 0xB0)));
            if (kinds & 4) ok |= (find_v)((w == 0xE1) & (x >= 0xB8) & (x <= 0xBB));
            find_m m = ~FIND_MASK(ok) & all;
            if (m) return (cx_usize)(p - hay) + FIND_AT(m);
        }
        p += FIND_STEP;
    }
#endif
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
#undef RX_ONES
#undef RX_HIGHS
#undef RX_HAS_ZERO
#undef FIND_STEP
#undef FIND_MASK
#undef FIND_AT
#undef FIND_ALL

cx_usize cx_str_find_last(cx_str hay, cx_str needle) {
    if (needle.len > hay.len) return CX_NOT_FOUND;
    if (needle.len == 0) return hay.len;
    cx_u8 first = needle.ptr[0];
    for (cx_usize i = hay.len - needle.len + 1; i-- > 0;) {
        if (hay.ptr[i] == first && memcmp(hay.ptr + i + 1, needle.ptr + 1, needle.len - 1) == 0) return i;
    }
    return CX_NOT_FOUND;
}

