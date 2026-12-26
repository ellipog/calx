---
title: std.schedule
description: Runs a program's real threads in every order that can matter, or in many at random, and gives the order that fails back to run again.
---

# `std.schedule`

What threads do depends on which goes first, so a test that passes a thousand times can fail the next. `every_schedule` runs its body once for each order that can matter, on real threads of which one goes at a time.

```calx
import std.schedule.{explore}
import std.thread.{Task}

struct Adds {
    out: Sender<i32>
    n: i32
}

impl Task for Adds {
    fn run(own self) {
        var me = self
        me.out.send(me.n)
    }
}

fn first_of_two() -> i32 {
    var from = Receiver<i32>()
    let a = unsafe { Thread.spawn(Adds { out: from.sender(), n: 1 }) }
    let b = unsafe { Thread.spawn(Adds { out: from.sender(), n: 2 }) }
    let first = from.wait() ?? 0
    a.join()
    b.join()
    return first
}

fn main() {
    let any = explore(|| assert(first_of_two() > 0))
    println("{any.outcome}")    // out: Verified
    let one = explore(|| assert(first_of_two() == 1, "the second came first"))
    match one.outcome {
        Failed { why, .. } => println("{why}"),    // out: assertion failed: the second came first
        _ => println("not found"),
    }
}
```

In a test, `every_schedule(|| ...)` fails at the first order that does, and `random_schedules(|| ...)` runs the body in 1,000 orders chosen at random, for one with too many to try them all. A run fails if a thread panics, or if threads are left waiting for something that never comes. The steps that led there are printed, with as few turns away from the plain order as could be found, and a `--replay` that takes them again:

```console
$ calx test work.calx loses_one --replay 1-...
```

| Item | Does |
| --- | --- |
| `every_schedule(body, limits)` | Tests that `body` fails in no order |
| `random_schedules(body, runs: 1000, limits)` | Tests that it fails in none of `runs` orders chosen at random. `calx test --seed` and `--inputs` choose others |
| `explore(body, limits) -> Report`, `sample(body, seed, limits) -> Report` | The same, for a program to look at in place of failing a test |
| `choose(n) -> usize` | One of `n` numbers, such as which message is lost. A check tries each |
| `point()` | Lets other threads go here. Threads that share memory with `unsafe` and without atomics need one before each use of it |
| `checking() -> bool` | Whether a check runs this thread |
| `with_loop_order(order, f)` | Runs `f` with the iterations of its `parallel for` loops in an order that `order` picks |

## What the answer means

| `Outcome` | |
| --- | --- |
| `Verified` | The body ran in every order that can matter, and none failed |
| `Bounded(n)` | It ran in every one with at most `n` turns away from the plain order, which is what `Limits { turns: some(n) }` asked for. Most mistakes need one or two |
| `Sampled(n)` | It ran in `n` orders at random, and none failed. That's fewer than it was to try if the time or the memory ran out first, and `random_schedules` then passes and says so |
| `Failed { why, at }` | One failed |
| `Inconclusive(why)` | It ran into a limit first, so it can't say. `every_schedule` fails |
| `Unsupported(why)` | The body isn't one whose order can be chosen, such as one with more than 64 threads, or with a `parallel for` whose iterations use atomics |

`Verified` is about the body as it's written: with its number of threads, its messages, and nothing from outside that changes. An order is skipped only if it swaps steps that don't touch the same thing, so it would lead to the same state. `tests/std/schedule_orders.calx` tests that against runs of every order.

`Limits` holds how far to go: `runs`, `steps` in one run, `milliseconds`, `memory`, and `turns`. `left_waiting: true` allows threads that still wait as the body ends, and `left_unread: false` doesn't allow messages that nothing takes. `random_schedules` goes by its own `runs`, not by the one here.

What a check sees is what threads do through the runtime: starting and joining, queues, `Global`s, atomics, sleeping, reading a clock, letting go of a `Shared` whose last owner drops more than memory, and `point`. In a check, time is the check's own: a `sleep` takes no time, and `Instant.now()` gives what the sleeps and waits add up to. Each run starts with every `Global` empty, whatever the program put in it, so the body puts in what it needs.

What it doesn't see:

- **Memory shared with `unsafe`** and no atomics, except at a `point()`. Safe code can't share memory in that way.
- **Weaker orders of memory.** Atomics here happen in one order that every thread sees, whichever order the code asks for. So code that's wrong only because it uses `atomic_load_relaxed` where it needs `acquire` passes.
- **The number in a thread's name.** Threads without a name of their own are `thread 1`, `thread 2` and so on in the order they start. When two threads each start others, code that goes by those numbers isn't tried with them the other way round.
- **Threads that look again and again** for something to change. Each look is a step, so there's no end of orders. Wait on a queue instead, or use `turns`.

A `parallel for` runs its iterations on the thread that starts it, in the order they're written, one at a time, since safe code can't tell the orders apart. So does one on a pool, which two threads can then be in at once. `random_schedules` mixes the iterations up, for loops that share memory with `unsafe`, but it doesn't run two at once either. If the iterations take steps that others can see, as an atomic's are, that isn't every order, so `every_schedule` says that the body can't be checked.

A program that doesn't import `std.schedule` pays nothing for this: its runtime is built without it. A library built with `--lib` can't use it, so tests of one go in a file of their own, and neither can a WebAssembly module, which has no threads.
