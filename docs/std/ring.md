---
title: std.ring
description: A ring one thread puts items in and another takes them from, with no lock, allocation or wait on either side.
---

# `std.ring`

A ring that one thread puts items in and another takes them out of, without a lock, an allocation or a wait on either side.

It's for a thread that can't be late, such as one that a sound card calls every few milliseconds: it puts what it has in the ring and returns, whatever the thread at the other end is doing. The queues of [`std.thread`](thread.md) are for everything else, since they grow, and lock.

```calx
import std.ring.{Producer, ring}
import std.thread.{Task}

// What a callback would do every time it's called: put in what there is, and go.
struct Capture {
    out: Producer<i32>
}

impl Task for Capture {
    fn run(own self) {
        var out = self.out
        for block in 1..=5 {
            _ = out.push_or_drop(block * 100)
            out.wake()
        }
    }
}

fn main() {
    let (producer, consumer) = ring<i32>(64)
    let t = unsafe { Thread.spawn(Capture { out: producer }) }
    var from = consumer
    var sum = 0
    while unsafe { from.wait() } {
        while let x = from.try_pop() {
            sum += x
        }
    }
    println("{sum}, {from.counts().dropped} dropped")    // out: 1500, 0 dropped
    t.join()
}
```

`ring<T>(capacity)` makes the memory once, for any capacity from 1, and gives the two ends, a `Producer<T>` and a `Consumer<T>`. It panics for a capacity of 0, and for one there's no memory for. Each is one value with one owner, and `Send`, so one thread puts in and one takes out, and the compiler refuses anything else. `T` has to be `Copy` and `Send`: a sample, a time and a length, or the id of a buffer in a [pool](buffers.md).

## The producer

| Item | Does |
| --- | --- |
| `p.try_push(value) -> T?` | Puts it in, or gives it back when the ring is full, which counts as refused |
| `p.push_or_drop(value) -> bool` | Puts it in, or drops it when the ring is full, which counts as dropped. Gives whether it went in |
| `p.try_push_all(values, from, count) -> usize` | Puts in as many of `values[from..from + count]` as there's room for, and gives how many. The consumer sees all of them at once, or none. The rest count as refused |
| `p.wake()` | Wakes the consumer if it sleeps in `wait`, and sets the `bell` |
| `p.bell(event: own Event)` | Has `wake`, and the producer's end, set this [event](sync.md#events) too, for a consumer that waits for several things |
| `p.room()`, `p.capacity()` | How many more there's room for, of how many. There may be more room by the time it's used, and never less |
| `p.is_abandoned()` | Whether the consumer has ended |
| `p.counts() -> Counts` | What went through so far |
| `p.close()` | Ends it now, as the end of its scope does |

The pushes never wait, allocate or call the system. `wake` is a fence and a load when nobody sleeps and there's no bell. Otherwise it's a call to the system, which doesn't wait either. One after a batch is enough. Without it a consumer in `wait` sleeps on.

## The consumer

| Item | Does |
| --- | --- |
| `c.try_pop() -> T?` | Takes the oldest item, or gives `none` when there isn't one |
| `c.try_pop_all(mut out, most) -> usize` | Takes up to `most` items to the end of `out`, no more than it has room for without growing, and gives how many |
| `c.skip(n) -> usize` | Drops up to `n` of the oldest, which count as skipped |
| `c.keep_newest(n) -> usize` | Drops all but the newest `n`, which count as skipped |
| `c.wait(ns) -> bool` | Sleeps until there's something to take, and gives whether there is. It gives `false` when the time is up, or at once when the ring is empty and the producer has ended. Needs `unsafe` |
| `c.len()`, `c.capacity()` | How many there are to take, of how many it holds. There may be more by the time it's used, and never fewer |
| `c.is_finished()` | Whether it's empty and the producer has ended |
| `c.counts() -> Counts` | What went through so far |
| `c.close()` | Ends it now. What it hasn't taken is dropped |

## When it's full

The ring never grows and never overwrites, and the caller says what goes:

- **Refuse**: `try_push` gives the item back, and the producer keeps it, counts on, or gives up.
- **Drop the newest**: `push_or_drop`. What's in the ring stays, in order.
- **Drop the oldest**: the consumer does it, with `keep_newest` or `skip`, as it finds it has fallen behind. The producer can't, since the consumer may be reading the oldest item at that moment. So a producer that has to put its newest item in no matter what needs a ring with room for the time the consumer may be away.

`Counts` has `pushed`, `refused`, `dropped` and `skipped`, each a `u64`. The producer's are written before its call returns, and either end can read all of them. The counters are read separately with relaxed loads. Once both ends are idle, what's in the ring is `pushed`, less `skipped` and what was taken. During a push or pop, use the positions read by `len` or `room` instead of inferring the contents from the counters.

## What is done by when

| Where a call takes effect | |
| --- | --- |
| A push that puts something in | At its store of the producer's position, with release. Before it, the consumer sees none of the call's items, and after it all |
| A pop, `skip` or `keep_newest` | When it removes items, at its store of the consumer's position, with release, once any copies are complete. From then on the producer may write there |
| A push that finds it full, a pop that finds it empty | At its load of the other end's position, with acquire. An end reads it only when what it read last isn't enough, so in a push that has room and a pop that has an item nothing is shared but the item and the end's own position |

| One end | The other | By then |
| --- | --- | --- |
| Puts an item in | Takes that item | All the producer did before the push is done |
| Takes an item | Puts one in its place | The consumer has read the item |
| `wake` after a push | A `wait` | The item is seen, or the wake finds the consumer asleep: each side has a sequentially consistent fence between what it changes and what it looks at, so one sees the other |
| Ends | `is_finished`, `is_abandoned`, or a `wait` that gives `false` for it | All that end did is done, and its last item is there |

Each end writes to 128 bytes of its own, so neither slows the other by writing next to it. Positions count from 0 to twice the capacity and start again. So a ring that's full, with positions the capacity apart, is never taken for an empty one, with equal ones, and no counter wraps in a way that isn't the usual one. The tests go through every order in which the two ends' steps can happen, with what each processor may still be holding back, in [a model of the ring](../../tests/thread/ring_model.calx), and show that a ring with a weaker order in any one place goes wrong.

## Limits

- One thread at each end. For several producers, give each a ring, and have the consumer wait for their bells in a [`WaitSet`](sync.md#events).
- The last end to go frees the memory. A thread that can't be late shouldn't be it: have the thread that started it stop it, wait until it's done with its end, and drop that.
- Inside a `parallel for`, putting items in, taking them out and asking what's there panic, since what each iteration found would depend on timing.
- WebAssembly modules have no threads, so `std.ring` isn't there.

`std.ring` is written in Calx: [std/ring.calx](../../std/ring.calx).
