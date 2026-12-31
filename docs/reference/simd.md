---
title: SIMD vectors
description: Portable fixed-width SIMD vector types, arithmetic, masks, shuffles, loads, stores, and bit-exact floating-point semantics across x86-64, Arm64, and wasm32.
---

# SIMD vectors

Fixed-width SIMD vector types hold 2 to 32 numeric lanes in one `Copy` value and lower to vector instructions on each target (AVX2 on `x86-64-v3`, SSE on `x86-64-v2` and `x86-64`, NEON on `aarch64`, and scalar or SIMD lowering on `wasm32`) (CLX-710).

```calx
fn dot8(a: f32x8, b: f32x8) -> f32 {
    return (a * b).reduce_add()
}

fn main() {
    let a = f32x8.load_array([1.0f32, 2.0f32, 3.0f32, 4.0f32, 5.0f32, 6.0f32, 7.0f32, 8.0f32])
    let b = f32x8.splat(2.0f32)
    let c = a + b
    println("{c[0]} {c[7]} {dot8(a, b)}")    // out: 3.0 10.0 72.0
}
```

## Types

Every vector type is 128 bits (16 bytes) or 256 bits (32 bytes) wide, `Copy`, and comparable with `==` and `!=` (all lanes equal).

| Width | Float | Signed integer | Unsigned integer |
| --- | --- | --- | --- |
| 128-bit | `f32x4`, `f64x2` | `i8x16`, `i16x8`, `i32x4`, `i64x2` | `u8x16`, `u16x8`, `u32x4`, `u64x2` |
| 256-bit | `f32x8`, `f64x4` | `i8x32`, `i16x16`, `i32x8`, `i64x4` | `u8x32`, `u16x16`, `u32x8`, `u64x4` |

- `v[i]` reads lane `i` (`usize` index). `v.with(i, x)` returns a copy with lane `i` replaced by `x`.
- `v.to_array()` returns the lanes as a fixed-size array `[T; N]`.
- On 256-bit types, `v.lo()` and `v.hi()` return the low and high 128-bit halves, and `V.from_halves(lo, hi)` joins two 128-bit halves into a 256-bit vector.

## Constructing and memory access

| Call | Gives |
| --- | --- |
| `V.zero()` | All lanes zero |
| `V.splat(x)` | All lanes set to `x` |
| `V.new(a, b, ...)` | A vector from one argument per lane |
| `V.load_array(arr)` | A vector loaded from a `[T; N]` array |
| `V.load(ptr)` | Unaligned load from `*const T` (`unsafe`) |
| `v.store(ptr)` | Unaligned store to `*T` (`unsafe`) |
| `V.load_u8(ptr)` | Zero-extending load of `N` bytes into `i32x8`, `i32x4`, `i16x16`, or `i16x8` (`unsafe`) |
| `i32x8.from_u64_bytes(w)` | Zero-extends the 8 little-endian bytes of a `u64` into an `i32x8` |
| `i32x4.from_u32_bytes(w)` | Zero-extends the 4 little-endian bytes of a `u32` into an `i32x4` |
| `V.from_bits(u)` | Bit-casts an unsigned integer vector of the same shape to a float vector (`f32x4`, `f32x8`, `f64x2`, `f64x4`) |

```calx
fn main() {
    var xs: [i32; 4] = [10, 20, 30, 40]
    unsafe {
        let v = i32x4.load(xs.as_ptr())
        (v + i32x4.splat(5)).store(xs.as_mut_ptr())
    }
    println("{xs[0]} {xs[1]} {xs[2]} {xs[3]}")    // out: 15 25 35 45
}
```

## Operators and math

- **Float vectors** support `+`, `-`, `*`, `/`, unary `-`, and `abs()`, `sqrt()`, `floor()`, `ceil()`, `rint()`, `mul_add(b, c)`, `min(b)`, `max(b)`, `fast_min(b)`, `fast_max(b)`, `clamp(lo, hi)`, `to_bits()`.
- **Integer vectors** support wrapping `+`, `-`, `*`, unary `-`, bitwise `&`, `|`, `^`, `~`, shifts `<<` and `>>` (by a scalar count or per-lane vector count), and `min(b)`, `max(b)`, `clamp(lo, hi)`. Signed integer vectors also have `abs()`.
- **Exact floating-point semantics:** `+`, `-`, `*`, `/` follow strict IEEE-754 rounding without implicit FMA contraction (`-ffp-contract=off`), matching scalar Calx floats bit for bit. Use `a.mul_add(b, c)` when a fused multiply-add is wanted. `min` and `max` follow IEEE-754 minimum/maximum; `fast_min` and `fast_max` lower directly to hardware min/max instructions when inputs are known non-NaN.
- **Reductions:** `reduce_add()`, `reduce_min()`, and `reduce_max()` fold lanes to a scalar of the lane type.
- **Multiply-add:** `i16x8.madd(b) -> i32x4` and `i16x16.madd(b) -> i32x8` multiply adjacent signed 16-bit lane pairs and sum each pair into a 32-bit lane (`pmaddwd` on x86).

## Masks, comparisons, and selection

Lane-wise comparisons (`eq`, `ne`, `lt`, `le`, `gt`, `ge`) return a signed integer mask vector of the same lane count and element width (`i32x8` for `f32x8`, `i64x4` for `f64x4`, and so on), with `-1` (all bits set) for true lanes and `0` for false lanes.

| Method | Gives |
| --- | --- |
| `a.eq(b)`, `ne`, `lt`, `le`, `gt`, `ge` | Lane-wise mask vector (`-1` or `0` per lane) |
| `mask.select(when_true, when_false)` | Picks lanes from `when_true` where the mask's sign bit is set, else `when_false` |
| `mask.any()` | `true` if any lane's sign bit is set |
| `mask.all()` | `true` if every lane's sign bit is set |
| `v.movemask()` | Bitmask of each lane's sign bit, packed into a `u32` |

```calx
fn main() {
    let a = f32x4.load_array([1.0f32, 5.0f32, 3.0f32, 7.0f32])
    let b = f32x4.splat(4.0f32)
    let m = a.gt(b)
    let picked = m.select(a, f32x4.zero())
    println("{m.any()} {m.all()} {m.movemask()} {picked[1]} {picked[2]}")    // out: true false 10 5.0 0.0
}
```

## Shuffles, permutations, and conversions

| Method | Gives |
| --- | --- |
| `V.shuffle(a, b, i0, i1, ...)` | Constant-index lane shuffle across `a` (`0..N`) and `b` (`N..2*N`) |
| `v.permute(idx)` | Runtime lane lookup on `f32x8`, `i32x8`, or `u32x8` with an `i32x8` index vector. The low three bits of each index select the input lane (`vpermd`/`vpermps` on AVX2) |
| `v.bitcast<U>()` | Reinterprets the vector's bits as another SIMD type `U` of the same byte size |
| `v.to_f32x4()` | Converts `f64x4`, `i32x4`, or `u32x4` lanes to `f32x4` |
| `v.to_f64x4()` | Converts `f32x4`, `i32x4`, or `u32x4` lanes to `f64x4` |
| `v.to_f32x8()` | Converts `i32x8` or `u32x8` lanes to `f32x8` |
| `v.to_f64x2()` | Converts `i64x2` or `u64x2` lanes to `f64x2` |
| `v.trunc_i32x4()` | Truncates `f64x4` or `f32x4` lanes toward zero into `i32x4` |
| `v.trunc_i32x8()` | Truncates `f32x8` lanes toward zero into `i32x8` |

## In C

Each vector type emits a clang `ext_vector_type` typedef (`cx_f32x8`, `cx_i32x4`, and so on). Loads and stores use unaligned `memcpy` helpers, so callers do not need 16- or 32-byte pointer alignment. Builds with `--cpu x86-64-v3` emit AVX2 instructions directly; `--cpu x86-64-v2` and `aarch64` split 256-bit vectors across two 128-bit SSE or NEON registers automatically.
