---
title: std.probe
description: Counts what a part of a program makes its thread do as it runs - allocations, frees, locks, waits and calls to the system - to test hot code.
---

# `std.probe`

A [contract](../reference/contracts.md) such as `@realtime` says what a function can't do, as far as the compiler can work it out. `Counts` looks at it from the other side: the runtime counts what the thread does as it does it, without asking the compiler. A test that runs the function and finds that nothing was counted checks both.

```calx
import std.probe.{Counts}

fn sum(xs: List<i32>) -> i64 {
    var total = 0i64
    for x in xs {
        total += i64(x)
    }
    return total
}

fn doubled(xs: List<i32>) -> List<i32> {
    return xs.map(|x| x * 2)
}

fn main() {
    let xs: List<i32> = [1, 2, 3]

    var before = unsafe { Counts.now() }
    let total = sum(xs)
    var did = unsafe { Counts.now() }.since(before)
    println("{total} {did.is_quiet()}")    // out: 6 true

    before = unsafe { Counts.now() }
    let twice = doubled(xs)
    did = unsafe { Counts.now() }.since(before)
    println("{twice} {did.is_quiet()} {did.allocations} {did.bytes}")    // out: [2, 4, 6] false 1 12
}
```

| Item | Does |
| --- | --- |
| `Counts.now() -> Counts` | What this thread has done since it started. `unsafe`, since how often a lock is asked for depends on what else has run |
| `c.since(earlier: Counts) -> Counts` | What was done between the two |
| `c.is_quiet() -> bool` | Whether nothing was counted |

| Field | Counts |
| --- | --- |
| `allocations` | Each time memory was asked for, for a new block or for another size of one |
| `bytes` | The bytes asked for |
| `frees` | The blocks given back. A block that moves as it gets another size isn't counted here |
| `locks` | Each time the runtime asked for a lock, whether or not another thread had it, and each time it asked again |
| `waits` | Each time the runtime slept or waited, for another thread, a program or the network, and each turn of a loop that looks again |
| `system` | Each time the runtime called the system for something that can take its time: files, the terminal, the network, programs, threads, libraries, random numbers, and memory from the system |

A program that uses the module gets a runtime built to count, so it's for tests rather than for what's shipped, and its times aren't the program's own. The runtime of other programs is as it was.

## What the counts can't see

Counting nothing doesn't show that nothing happened. These aren't counted:

- **The program's own C**, the C in [packages](../guide/packages.md#c-and-c-in-a-package), and SQLite and libopus. An `extern` function that allocates or waits counts nothing.
- **Quick questions to the system**: the clock, what it says of the process, a thread, the machine or a function in an open library, and setting up locks, threads and signal handlers.
- **Waking another thread.** Only the waiting is counted.
- **A debug build's allocator.** It takes memory from the C library's `malloc`, whose locks and calls to the system aren't seen. `--release` has Calx's own allocator, whose are, so measure `locks` and `system` there.
- **What the system does by itself**: memory put on disk or touched for the first time, and a thread stopped so that another can run.
- **What the system's libraries do inside a call** that is counted, or in one that isn't thought to take long, such as reading a clock. A request through libcurl counts as waiting, but not what libcurl allocates, locks and sends for it.
- **Other threads.** Each has its own counts, so take them on the thread that does the work. A thread that waits for the measured one isn't seen either.
- **Loops in Calx** that spin on an [atomic](../reference/unsafe.md#pointers). Only the runtime's own turns are counted.
- **Ways not taken.** Only what ran is counted. A full buffer, an error or a first use needs a test of its own, and a contract covers them all.

Counts start at the thread's start, so what a thread does once, such as filling its store of small blocks, falls in whichever part comes first. Run the code once before you measure it, if that's not what you're after, and measure the first run on its own if it is.

It can't be used in a library made with `calx build --lib`, which runs on the runtime of the program that opens it, nor in a [WebAssembly](../reference/command.md#webassembly-wasm32) module: both are errors. Use it in the program.

The one C function behind it is `cx_probe_read`, in `calx_rt.c`, and what's counted is in `calx_probe.h`.
