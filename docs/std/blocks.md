---
title: std.blocks
description: Parallel sums, fills and collected lists whose result never depends on the number of threads, with a grain that keeps small jobs where they're called.
---

# `std.blocks`

A [`parallel for`](../reference/parallel.md) runs a loop's turns at once and refuses one whose turns depend on each other. A sum depends on every turn, so it needs its own shape: split the elements into blocks, add up each block at once with the others, and join what they gave.

`std.blocks` does that, and always gives the same answer. The blocks are worked out from the number of elements and the grain alone, never from how many threads there are or how long anything takes, and what they give is joined from the first to the last. So a result is the same with one worker and with sixteen, floats included.

```calx
import std.blocks

fn main() {
    var xs: List<f64> = [0.0; 100000]
    blocks.fill(mut xs, 4096, |i| 1.0 / (f64(u32.wrap(i)) + 1.0))

    // Added up in blocks of 4,096, then the blocks' sums from the first to the last.
    let sum = blocks.reduce(xs.len(), 4096, 0.0, |a, b| {
        var s = 0.0
        for i in a..b {
            s += xs[i]
        }
        s
    }, |x, y| x + y)
    println("{sum:.6}")    // out: 12.090146

    // The numbers of the elements that pass a test, in order.
    let large = blocks.collect(xs.len(), 4096, |a, b| {
        var found = List<usize>()
        for i in a..b {
            if xs[i] > 0.24 {
                found.push(i)
            }
        }
        found
    })
    println("{large}")    // out: [0, 1, 2, 3]
}
```

## Items

| Item | Does |
| --- | --- |
| `reduce(n, grain, zero, block, join) -> T` | Joins what `block` gives for each block of `n` elements, starting from `zero`: `join(join(zero, block(0, grain)), block(grain, 2 * grain))` and so on. `block` is given the first element's number and the one after the last's |
| `reduce_with(mut parts: List<Padded<T>>, n, grain, zero, block, join) -> T` | The same with the memory it needs, a [`Padded`](layout.md#cells-for-threads) cell for each block, in a list the caller keeps, so a loop that's run again allocates nothing |
| `fill(mut out, grain, f)` | Sets each element of `out` to `f` of its number |
| `collect(n, grain, block) -> List<T>` | The lists `block` gives, one after another in the blocks' order, whatever order they were done in |
| `balance(costs: List<u32>, parts: usize) -> List<usize>` | Where to cut a list whose elements cost different amounts, so that `parts` stretches cost about the same: stretch `p` is from `cuts[p]` to `cuts[p + 1]`. No stretch costs more than an even share and one element more |
| `grain_for(n, least) -> usize` | A grain for `n` elements, of which `least` are worth waking a thread for: enough for at most 256 blocks |
| `plan(n, grain) -> Plan`, `block_count(n, grain) -> usize` | What `reduce` and `collect` do with `n` elements: `Plan.InPlace`, or `Plan.Blocks(count)`. `fill` runs in place at the same `n`, and otherwise in runs of the runtime's choice |

## Choosing a grain

- **Small jobs stay where they are.** When the elements aren't more than one block, the work is done where it's called, one block after another, with no thread woken. Waking one takes microseconds, so a block should be about 50 microseconds' work: thousands of additions, or a few of something slow.
- **It's part of a float's answer.** Adding floats in another order rounds differently, so a sum in blocks of 4,096 can differ in the last digits from one in blocks of 1,000, or from a plain loop's. It doesn't differ between machines or runs. Integers, least and greatest give the same for every grain.
- **Give a fixed one, or `grain_for`'s**, which is worked out from its two numbers and so is the same everywhere. One worked out from the number of processors would bring back what this module is for avoiding.
- **Blocks are shared out as threads come free**, so ones that take longer than others don't hold up the rest. When single elements do, as a few regions of a world hold most of its players, `balance` cuts the list by cost first.

## What it won't do

The closures only look at what they capture, so no two blocks can touch the same memory: one that changes a variable outside it is an error, as in any closure passed to an `Fn` bound. A `parallel for` that would do the same says which variable its turns share ([what it refuses](../reference/parallel.md)). Nothing in Calx is made parallel unless the program asks.

A panic in a block is the program's panic, with the block's place, as in a `parallel for`.

`std.blocks` is a Calx module: [std/blocks.calx](../../std/blocks.calx).
