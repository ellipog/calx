---
title: std.kernels
description: Loops over whole lists that become vector code - mixing and converting audio, BGRA to NV12 and I420, moving points, finding overlapping boxes and palettes.
---

# `std.kernels`

Some loops run over every sample, pixel or position a program has, many times a second. Written out by hand they often stay one element at a time: an [index check](../reference/lists.md) in the way, a stride clang doesn't see through, or a sum whose order it can't change. `std.kernels` has the common ones, written so they become vector code.

Each gives exactly what the plain loop in its description gives, bit for bit, at every length and offset, on every processor and at every [`--cpu` level](../reference/command.md#processor-levels). There are two exceptions:

- **Which NaN a NaN is** can differ, as its sign and payload can between two builds of any program. Whether a value is NaN can't.
- **On 32-bit Arm**, `sum_f32` and `overlap_ids` take subnormals, those closer to 0 than `f32.MIN_POSITIVE`, as 0. That's how its vectors work.

```calx
import std.kernels
import std.kernels.{Box3, Boxes, Colors, Matrix, Range, Rows}

fn main() {
    // Two voices into one, the sums clamped rather than going round.
    var out: List<i16> = [30000, -30000, 100]
    kernels.mix_i16(mut out, [10000, -10000, 5])
    println("{out}")    // out: [32767, -32768, 105]

    // Half as loud, from element 1 on.
    kernels.mix_scaled_i16(mut out, [1000, 1001], 16384, at: 1)
    println("{out}")    // out: [32767, -32268, 606]

    // A white and a black pixel over two more, as video has them.
    let px: List<u8> = [255, 255, 255, 0, 0, 0, 0, 0, 0, 0, 255, 0, 255, 0, 0, 0]
    var y: List<u8> = [0; 4]
    var uv: List<u8> = [0; 2]
    let c = Colors.new(Matrix.Bt709, Range.Limited)
    kernels.bgra_to_nv12(mut y, Rows { at: 0, stride: 2 }, mut uv, Rows { at: 0, stride: 2 }, px, Rows { at: 0, stride: 8 }, 2, 2, c)
    println("{y} {uv}")    // out: [235, 16, 63, 32] [150, 153]

    // Which boxes one overlaps.
    var boxes = Boxes.new()
    boxes.push(Box3 { min_x: 0.0, min_y: 0.0, min_z: 0.0, max_x: 1.0, max_y: 1.0, max_z: 1.0 })
    boxes.push(Box3 { min_x: 5.0, min_y: 0.0, min_z: 0.0, max_x: 6.0, max_y: 1.0, max_z: 1.0 })
    var hits: List<u32> = []
    kernels.overlap_ids(mut hits, boxes, Box3 { min_x: 5.5, min_y: 0.5, min_z: 0.5, max_x: 9.0, max_y: 9.0, max_z: 9.0 })
    println("{hits}")    // out: [1]
}
```

Most take `at`, where the stretch starts in the list that's written, `from`, where it starts in the one that's read, and `n`, how many elements it is. Left out, they're 0, 0 and the rest of the list that's read.

## Audio

| Function | Does |
| --- | --- |
| `mix_i16(mut out, src, at, from, n)` | Adds `src` to `out`, each sum clamped to an `i16`'s range |
| `mix_scaled_i16(mut out, src, gain, at, from, n)` | Adds `src` times `gain / 32768`, the product rounded to the nearest, halves up, and the sum clamped. `gain` is from -65535 to 65535 |
| `mix_within_i16(mut xs, at, from, n)` | Adds a stretch of a list to another of the same list, as an echo is made. They may overlap: what's added is what the list held before the call |
| `mix_f32(mut out, src, gain, at, from, n)` | Adds `src` times `gain`, 1.0 if it's left out. Nothing is clamped |
| `sum_f32(xs, from, n) -> f32` | The sum, added up in eight lanes: element `i` goes to lane `i % 8`, then the lanes are added in order, then the elements left over. It isn't always the sum a plain loop gives, since floats round at each addition, but it's the same one everywhere |
| `i16_to_f32(mut out, src, at, from, n)` | Each sample divided by 32768, which is exact |
| `f32_to_i16(mut out, src, at, from, n)` | Each times 32768, clamped, then rounded to the nearest, halves to the even one. A NaN gives 0. No dither is added |
| `i24_to_f32(mut out, src, at, from, n)` | 24-bit samples, three bytes each from the lowest up as a WAV file has them, divided by 8388608. `from` and `n` count samples |
| `f32_to_i24(mut out, src, at, from, n)` | The other way, rounded as `f32_to_i16` rounds. `at` counts samples |
| `interleave2(mut out, left, right, at, from, n)` | Two channels into one list, a sample of each in turn. `at` counts pairs. For any `Copy` element |
| `deinterleave2(mut left, mut right, src, at, from, n)` | The other way. `from` and `n` count pairs |

## Colour

| Item | Does |
| --- | --- |
| `Colors.new(matrix: Matrix, range: Range) -> Colors` | The numbers a conversion uses: `Matrix.Bt601` for standard definition and JPEG or `Matrix.Bt709` for high definition, with `Range.Limited`, brightness from 16 to 235, or `Range.Full`, 0 to 255 |
| `c.y(r, g, b) -> u8`, `c.uv(r4, g4, b4) -> (u8, u8)` | One pixel's brightness, and the colour of four pixels from their sums: what the functions below work out |
| `Rows { at, stride }` | Where a picture's rows are in a list: the first at `at`, and each `stride` elements after the one before |
| `bgra_to_nv12(mut y, y_rows, mut uv, uv_rows, px, px_rows, width, height, c)` | A picture of 4 bytes a pixel, blue, green, red and one that's ignored, as NV12: a Y a pixel, and a U and a V for each square of four |
| `bgra_to_i420(mut y, y_rows, mut u, u_rows, mut v, v_rows, px, px_rows, width, height, c)` | The same with the Us and the Vs in planes of their own |
| `unsafe bgra_to_nv12_at(...)` | `bgra_to_nv12` between pointers, for a picture that isn't in a list, such as a mapped texture's |

- **The numbers are integers in 65536ths**, each the exact one rounded to the nearest, except green's, which makes white exactly 235 or 255 and a grey's U and V exactly 128. The results round to the nearest, halves up.
- **U and V are of the average of four pixels**, so the colour sits in the middle of the square. A width or height that's odd counts its last column or row twice.

## Movement, boxes and palettes

| Function | Does |
| --- | --- |
| `advance_f32(mut x, v, dt, at, from, n)`, `advance_f64` | Moves each position by its speed: `x[at + i] += v[from + i] * dt` |
| `bounce_f32(mut x, mut v, dt, low, high)` | The same, and keeps each from `low` to `high`: one that would pass an end stops there, and its speed turns round. A NaN stays as it is |
| `overlap_ids(mut out, boxes: Boxes, q: Box3)` | The numbers of the boxes that overlap `q`, from the lowest, in place of what `out` held. Boxes that only touch don't overlap, and one with a NaN overlaps nothing. `Boxes` has `push`, `len` and `clear`, which keeps the memory |
| `lookup(mut out, src, table, at, from, n)` | Each index's entry in `table`, such as a pixel's colour. Every index is checked before anything is written |
| `pack4(mut out, src, at, from, n)`, `unpack4(mut out, src, n, at, from)` | Indexes from 0 to 15, two to a byte, the first in the low half, and back |

## Notes

- **[`calx analyze`](../reference/command.md#finding-what-costs-time)** says which of a program's own loops didn't become vector code, and why.
- **They check once.** A stretch that isn't all in its list panics before anything is changed, and the panic is at the call's line.
- **They don't allocate**, but for `overlap_ids`, which makes room in `out` for every box the first time. A list that's used again takes nothing more.
- **Two lists never overlap**, since a `mut` view is the only way to what it's of. For two stretches of one list there's `mix_within_i16`.
- **No fast-math.** Nothing is added in another order or rounded once where the description rounds twice, so results can be compared, recorded and sent to another machine.
- **The processor's level is the program's.** They use the vectors of the [`--cpu` level](../reference/command.md#processor-levels) the program is built for, x86-64-v3 unless it says otherwise, and never ask for more. At a level without them the same code works with shorter vectors, or one element at a time, and gives the same bits.

`std.kernels` is a Calx module: [std/kernels.calx](../../std/kernels.calx).
