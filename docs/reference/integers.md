---
title: Integers
description: Integer arithmetic in Calx matches Java's bit for bit - overflow, division, shifts and literals.
---

# Integers

Calx integers behave exactly as Java's, so code ported from Java computes what it computed there. Each rule here says what Calx does and how the emitted C does it, since every one of them is undefined or implementation-defined in C.

| Rule | Calx | Emitted C |
| --- | --- | --- |
| Overflow | `+`, `-`, `*` and unary `-` wrap (two's complement) for every integer type, as in Java | Arithmetic on the unsigned type of the same width, then conversion back. Also built with `-fwrapv` |
| Shifts | `<<`, `>>` and `>>>` work on `i32`, `i64`, `u32` and `u64`, and `<<` and `>>` on `usize`. A variable count is masked to 31 or 63, as in Java, and on a `usize` to its width less one. `>>` is arithmetic on signed types, and `>>>` is logical | `x << (n & 31)` |
| `MIN / -1` | Gives `MIN`. `MIN % -1` gives `0` | A branch on `-1` before dividing, which traps on x86 otherwise |
| Division by zero | **Panics**, for `/` and `%` on every integer type (D55). Java throws `ArithmeticException`, which ends the program where nothing catches it, as a panic does | A branch on zero, then the runtime's panic |
| Rounding | Division truncates toward zero, and the remainder takes the dividend's sign. `floor_div` and `floor_mod` are Java's `Math.floorDiv` and `Math.floorMod` | `/` and `%` after the checks |

```calx
fn main() {
    let max = i32.MAX
    let min = i32.MIN
    let minus_one = -1
    println("{max + 1} {min / minus_one} {min % minus_one}")   // out: -2147483648 -2147483648 0
    println("{-7 / 2} {-7 % 2} {(-7).floor_div(2)} {(-7).floor_mod(2)}")   // out: -3 -1 -4 1
    let byte: i8 = 127
    println("{byte + 1}")                       // out: -128
    let n = 33
    println("{1 << n} {-16 >> 2} {-16 >>> 28}")  // out: 2 -4 15
}
```

## Literals

- An integer literal takes its type from where it's used: `let x: u8 = 200`, `wide + 1` where `wide` is an `i64`, or an argument of type `u16`. When nothing gives it a type, it's an `i32`.
- A suffix fixes the type: `5i64`, `255u8`, `3usize`.
- A literal must fit its type, or it's a compile error. That includes hex: Java's `int` literal `0x9E3779B9` is a bit pattern that doesn't fit in an `i32`, so Calx writes it `i32.wrap(0x9E3779B9u32)`.
- A `usize` literal must fit in 32 bits, since `usize` is 32 bits on `wasm32` and `armv7-linux`.
- `-128i8` is one literal, so the minimum of each type can be written directly.

```calx
fn main() {
    let a: u8 = 200
    let b: i64 = 1 << 40
    println("{a} {b} {-128i8} {i32.wrap(0x9E3779B9u32)}")   // out: 200 1099511627776 -128 -1640531527
}
```

```calx
fn main() {
    let _a: u8 = 256     // error: 256 doesn't fit in `u8` (0 to 255)
    let _b: i32 = 0xFFFFFFFF   // error: doesn't fit in `i32`
    let _c = -1u32       // error: `u32` can't be negative
}
```

## Constant expressions

An expression made only of literals and constants is computed while compiling. If it overflows its type, that's a compile error, even though the same operation wraps at run time: a constant that overflows is almost always a mistake. Write `wrapping_add`, `wrapping_sub` or `wrapping_mul` when wrapping is what you mean.

```calx
fn main() {
    let _a = i32.MAX + 1               // error: this constant expression overflows `i32`
    let b = i32.MAX.wrapping_add(1)
    println("{b}")
}
```

## Operators

- Both sides of `+`, `-`, `*`, `/`, `%`, `&`, `|` and `^` have the same type. There's no mixing an `i32` with an `i64` ([conversions](conversions.md)).
- A shift's count can be any integer type. A constant count must be from 0 to the width minus one, since Java masks `x << 32` on an `int` to a shift by 0, which is never what was meant.
- `i8`, `i16`, `u8` and `u16` don't shift. Java promotes them to `int` first, and Calx makes that explicit: `i32(b) << 2`. Otherwise `u8(1) << 8` would be `0`, where Java's is `256`.
- A `usize` shifts as the unsigned type of its width does, so a size can be written as a power of two: `let limit: usize = 1 << 30`. Java has no unsigned type to match, and a `usize` is 64 bits on every system a release is for, where its shifts are `u64`'s.
- Unary `-` doesn't apply to unsigned types. `~` is bitwise not, for integers only.
- `>>>` on an unsigned type would be the same as `>>`, so it's an error there.

## Methods

| Method | Meaning |
| --- | --- |
| `x.abs()` | The absolute value, for signed types. `i32.MIN.abs()` is `i32.MIN`, as in Java |
| `x.min(y)`, `x.max(y)` | The smaller or larger |
| `x.wrapping_add(y)`, `wrapping_sub`, `wrapping_mul` | The same as `+`, `-` and `*`, which also wrap. In a constant expression they say that wrapping is meant |
| `x.floor_div(y)`, `x.floor_mod(y)` | Java's `Math.floorDiv` and `Math.floorMod`, for signed types. They panic on division by zero |
| `x.rotate_left(n)`, `x.rotate_right(n)` | The bits rotated by `n`, an `i32`, taken modulo the width, as Java's `Integer.rotateLeft` and `Long.rotateLeft` do. Negative `n` rotates the other way |
| `x.trailing_zeros()`, `x.leading_zeros()`, `x.count_ones()` | How many 0 bits are below the lowest 1 bit, and above the highest, and how many bits are 1, as an `i32`. They're counted in the type's own width, as Java's `numberOfTrailingZeros`, `numberOfLeadingZeros` and `bitCount` count them, so 0 has as many zeros as its type has bits: `0.trailing_zeros()` is 32, and `0u8.leading_zeros()` is 8. Each is one instruction where the processor has one, and works out while the program builds on a constant |
| `x.checked_add(y)`, `checked_sub`, `checked_mul` | `some` of the result, or `none` if it doesn't fit the type |
| `x.checked_div(y)`, `checked_rem` | `none` when `y` is 0. `MIN.checked_div(-1)` is `none`, since the result doesn't fit; `MIN.checked_rem(-1)` is `some(0)`, as Java's `%` gives |
| `x.saturating_add(y)`, `saturating_sub`, `saturating_mul` | The result, clamped to the type's range |
| `x.widening_mul(y)` | The whole product of two unsigned integers of a fixed width, `u8` to `u64`, as a tuple of its low and high halves: `u64.MAX.widening_mul(2)` is `(18446744073709551614, 1)`. It's one multiply, twice as wide, as Rust's `widening_mul` is, for arithmetic on numbers bigger than a `u64` and for picking random numbers (CLX-102) |

`u64.div_wide(high, low, by)` goes the other way: the number whose halves are `high` and `low`, divided by `by`, as a tuple of the quotient and the remainder. It's there for `u8` to `u64` too. The quotient must fit in the type, so it panics unless `high` is less than `by`, as it is when each step of a long division passes on its remainder. On x86-64 it's one `div` instruction, which C's 128-bit `/` can't use, since that has to handle quotients that don't fit (CLX-102).

```calx
fn main() {
    let (low, high) = u64.MAX.widening_mul(u64.MAX)
    println("{low} {high}")                    // out: 1 18446744073709551614
    println("{4000000000u32.widening_mul(3)}")  // out: (3410065408, 2)
    println("{u64.div_wide(high, low, u64.MAX)}")  // out: (18446744073709551615, 0)
}
```

## Parsing

`T.parse(text)` reads an integer from a `str` or a `String`, giving an [optional](optionals.md): `none` unless the whole text is one in range. It follows Java's `Integer.parseInt`: an optional `+` or `-`, then one or more digits, with no spaces, `_` or prefixes. Unsigned types take no `-`, not even before `0`, as `Integer.parseUnsignedInt`.

```calx
fn main() {
    println("{i32.parse("-42") ?? 0} {i32.parse("+7") ?? 0} {u8.parse("255") ?? 0}")    // out: -42 7 255
    println("{i32.parse("2147483648") == none} {i32.parse(" 1") == none} {u32.parse("-0") == none}")    // out: true true true
}
```

The digits are ASCII only. Java's `parseInt` also takes other scripts' digits, such as `"١٢"`; that's a deliberate difference, since no protocol or file format sends them.

`T.parse_radix(text, radix)` reads an integer type's digits in a base from 2 to 36, `0` to `9` and then letters in either case, as Java's `Integer.parseInt(s, radix)` and Python's `int(s, 16)` do, with the same sign rules and no `0x` prefix. A base outside 2 to 36 is a mistake in the program, so it panics.

```calx
fn main() {
    println("{u32.parse_radix("ff", 16) ?? 0} {i32.parse_radix("-101", 2) ?? 0} {u8.parse_radix("zz", 36) == none}")    // out: 255 -5 true
    println("{u64.parse_radix("1F600", 16) ?? 0} {u32.parse_radix("0xff", 16) == none}")    // out: 128512 true
}
```

## Checked and saturating arithmetic

Java's operators wrap, and so do Calx's. Code that wants to notice an overflow says so: the `checked_` methods return an [optional](optionals.md), and the `saturating_` methods stop at `MIN` or `MAX`. They work on every integer type, and compile to clang's overflow builtins, a single flag test.

```calx
fn main() {
    println("{i32.MAX.checked_add(1) == none} {i32.MAX.checked_add(-1) ?? 0}")   // out: true 2147483646
    println("{7.checked_div(0) == none} {i32.MIN.checked_div(-1) == none} {i32.MIN.checked_rem(-1) ?? 9}")   // out: true true 0
    println("{200u8.checked_add(56u8) == none} {0u32.checked_sub(1u32) == none}")   // out: true true
    println("{i32.MAX.saturating_add(1)} {250u8.saturating_add(10u8)} {3u8.saturating_sub(10u8)}")   // out: 2147483647 255 0
}
```
