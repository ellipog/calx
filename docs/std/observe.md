---
title: std.observe
description: Counters for what only a running program can say - its slowest turns, how full its queues got, how evenly threads shared work and how many bytes were copied.
---

# `std.observe`

Some things only a running program can say: which frame took 40 milliseconds, or that a queue was full every evening. `std.observe` has counters for them, and a report as text or JSON.

[`calx analyze`](../reference/command.md#finding-what-costs-time) says what can be known without running it: where the program takes memory, and which loops didn't become vector code.

They're plain values, with no clock, thread or lock of their own: a program puts the numbers in, keeps a counter for each thread and joins them. A program that doesn't import the module has none of it in its C.

```calx
import std.observe.{Latency, Moved, Pressure, Report}

fn main() {
    // Each frame's number and nanoseconds, with those over 16.7 ms as outliers.
    var frames = Latency.new(16_666_667)
    for i in 0u64..1000 {
        frames.add(i, if i == 612 { 41_000_000 } else { 9_000_000 + i })
    }
    println("{frames.outliers()} {frames.worst()[0]}")    // out: 1 (612, 41000000)

    // How many messages a queue with room for 64 held, each time one was put in.
    var queue = Pressure.new(64)
    for n in [3u64, 9, 64, 12] {
        queue.add(n)
    }
    queue.refuse()

    var moved = Moved.new()
    moved.add("frame to encoder", 8_294_400)

    var report = Report.new()
    report.latency("frames", frames)
    report.queue("outgoing", queue)
    report.moved("video", moved)
    print(report.to_text())
}
// out: frames: 1 of 1000 took over 16666667 ns; half took up to 9175039, 99% up to 9175039, and the slowest, number 612, 41000000 [observed]
// out: outgoing: held 64 at most, with room for 64; full at 1 of 4 looks, and 1 turned away [observed]
// out: video, frame to encoder: 8294400 bytes in 1 copy [observed]
```

## Items

| Item | Counts |
| --- | --- |
| `Latency.new(limit: u64)` | How long something took, over many times. Those over `limit` nanoseconds are outliers |
| `l.add(which: u64, ns: u64)` | A time, and what the program knows it by, as a frame's or a tick's number. It allocates nothing |
| `l.len()`, `l.outliers()`, `l.mean() -> f64?` | How many times, how many over the limit, and the mean |
| `l.quantile(per_mille: u64) -> u64?` | The time that so many thousandths took at most, 500 for the median and 999 for all but one in a thousand. At most 3.2% more than the time itself, and never more than the slowest |
| `l.worst() -> List<(u64, u64)>` | The 8 slowest, each its number and its nanoseconds |
| `Pressure.new(room: u64)`, `p.add(n: u64)`, `p.refuse()` | How full a queue was each time it was looked at, and what was turned away. `room` is 0 for one with no limit. Its fields are `room`, `most`, `looks`, `full` and `refused`, and `p.mean()` is what it held on average |
| `turns(n) -> List<Padded<Turn>>`, `turn(ns, items) -> Turn` | A cell for each of `n` blocks of work, off the others' [cache lines](layout.md#cells-for-threads), and what the thread that did one puts in it |
| `Workers.of(cells)`, `w.imbalance() -> f64?` | Each thread's time and elements, the busiest first, in `w.busy`, and the busiest one's time over the mean of those that did any: 1 when they shared it evenly. It's 1 too when one thread did everything, so look at `w.busy.len()` as well |
| `Moved.new()`, `m.add(way: str, bytes: u64)`, `m.total()` | The bytes copied from one place to another, by the name of the way they went |
| `l.join(other)`, `p.join(other)`, `m.join(other)` | Adds another counter's, as another thread's. Panics if the two have different limits, or room for different numbers |
| `Report.new()`, with `latency`, `queue`, `workers` and `moved` | The counters as findings with a name each |
| `r.to_text() -> String`, `r.to_json() -> Json` | The findings, a line each, or as JSON |

## Counting how work was shared

```calx
import std.observe.{turn, turns, Workers}
import std.time.{Instant}

fn main() {
    let blocks: usize = 16
    var cells = turns(blocks)
    parallel for b in 0usize..blocks {
        let start = unsafe { Instant.now() }
        var sum: u64 = 0
        for i in 0u64..20000 {
            sum += i * i % 7
        }
        assert(sum > 0)
        cells[b].value = turn(unsafe { Instant.now() }.nanos_since(start).max(1), 20000)
    }
    let w = Workers.of(cells)
    println("{w.blocks} blocks, {(w.imbalance() ?? 0.0) >= 1.0}")    // out: 16 blocks, true
}
```

An imbalance of 2 means the busiest thread had twice its share, so the loop took twice as long as it needed to: cut it into smaller blocks, or by cost with [`blocks.balance`](blocks.md).

## The JSON

`to_json` gives an object with `schema`, which is 1, `tool`, `"std.observe"`, and `findings`. Each has `kind`, `basis`, `name`, `message` and `values`, as those of [`calx analyze --json`](../reference/command.md#finding-what-costs-time) do. `basis` is always `"observed"` here, where `calx analyze` says `"static"` or `"guess"`, which tells a fact about a run from one about the code.

| `kind` | `values` |
| --- | --- |
| `latency` | `count`, `limit_ns`, `outliers`, `p50_ns`, `p99_ns`, `p999_ns`, `max_ns`, and `worst`, a list of `[number, ns]` |
| `queue` | `room`, `most`, `mean`, `looks`, `full`, `refused` |
| `workers` | `blocks`, `threads`, `imbalance`, and `busy`, a list of `[thread, ns, items]` |
| `movement` | `bytes`, `copies` |

`mean` and `imbalance` are `null` when there's nothing to work them out from. A number over `i64.MAX` is given as `i64.MAX`.

`std.observe` is a Calx module: [std/observe.calx](../../std/observe.calx).
