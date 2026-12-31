---
title: std.workers
description: A group of threads that ends before whoever made it goes on, with stopping, draining in order, and panics reported.
---

# `std.workers`

A group of threads that ends before whoever made it goes on.

A thread that's started and forgotten may still be working when what it works with is gone, and if it panics nobody hears of it but by the program ending. A `Group` owns the threads it starts: it can't end before they have, and it says how each went.

```calx
import std.stage.{Output, Policy, Took, stage}
import std.sync.{Stop}
import std.workers.{Ending, Group, Work}

struct Doubler {
    from: Output<i32>
    out: Sender<i32>
}

impl Work for Doubler {
    fn run(own self, stop: Stop) {
        var from = self.from
        from.stop_with(stop.share())
        var out = self.out
        loop {
            match unsafe { from.take() } {
                Took.Item(n, _) => out.send(n * 2),
                _ => break,
            }
        }
    }
}

fn main() {
    let (to, from) = stage<i32>(4, Policy.Refuse)
    var results = Receiver<i32>()
    var group = Group.new()
    _ = unsafe { group.start(String("doubler"), Doubler { from: from, out: results.sender() }) }!
    for n in 1..=3 {
        _ = to.send(n)
    }
    let report = unsafe { group.finish(Ending.Drain) }
    println("{report.workers[0].name} ended, {report.panics()} panicked")    // out: doubler ended, 0 panicked
    println("{results.next()} {results.next()} {results.next()}")    // out: some(2) some(4) some(6)
}
```

A worker is asked to stop, not made to. Its `run` is given a [`Stop`](sync.md#stopping), which it looks at between two pieces of work, or waits on together with what it waits for, as the `Output` here does. One that never looks is waited for for as long as it goes on.

A group can go on for as long as the program does and start a worker for each job. It lets go of the thread and the `Stop` of each worker that has ended the next time `start`, `running` or `panicked` is called, and keeps only its name and how it ended, for the report. If a worker left something behind that holds an end of its `Stop`, that hears then to end now.

| Item | Does |
| --- | --- |
| `interface Work { fn run(own self, stop: Stop) }` | What a worker does |
| `Group.new()` | A group with no workers yet |
| `g.start(name, work, after) -> WorkerId` | Starts a thread called `name` that runs `work`. `after` lists the workers that end before it, those it takes work from. Once the group has closed, the error is `work` itself, back again. Needs `unsafe` |
| `g.ends_before(first, second)` | Says that one worker ends before another, since it sends to it. Panics if that goes round |
| `g.close()` | Takes no more workers. Those there are go on |
| `g.cancel()` | Tells every worker to end now, without waiting, and takes no more |
| `g.running()`, `g.panicked()` | How many haven't ended, and the names of those that have panicked |
| `g.trouble() -> Event` | An event that's set once a worker has panicked, for a [`WaitSet`](sync.md#events) |
| `g.finish(how) -> GroupReport` | Ends the group, waits for every worker, and says how each ended, in the order they did, with one that ends before another in front of it. Needs `unsafe` |

## Ending

| How | Does |
| --- | --- |
| `Ending.Drain` | Tells each worker to finish what there is, but only once those that end before it have, so all the work that went in comes out. Once a worker has [panicked](#panics), it tells those that end before it to end now |
| `Ending.DrainWithin(ns)` | The same for `ns` nanoseconds, and then tells those that are left to end now. The report's `timed_out` says so |
| `Ending.Cancel` | Tells all to end now |

In each, the group first takes no more workers, then tells them, then waits for each thread to end. A group that's dropped does the same as `Cancel`. Cancellation is cooperative. The deadline in `DrainWithin` limits the time allowed for draining. A worker that ignores cancellation can still keep `finish` waiting. What a worker did is done by the time `finish` returns.

## Panics

A `GroupReport` has a `WorkerEnd` for each worker, with its `name` and the `panic` it ended with, or `none`.

A worker that panics ends alone. The panic is in the report, as [`std.panic`](panic.md) gives it, with the message, the place and the calls, and `trouble` is set at once. The others go on, and whoever has the group decides: go on without it, or `finish` with `Cancel`.

As with `isolate`, what the worker had is never dropped, since it may be half-written. So the ends of queues and stages it had stay open. A worker waiting on such an end must also listen to its own `Stop`. During `finish`, one that ends after it is told to finish, as after any worker, and with `Drain` those that end before it, directly or by way of others, are told to end now, since nobody takes what they send it. What those still had to do isn't done then, also for others they send to. A [`Lock`](sync.md#locks) it had stays taken.

The same goes for the thread that has the group: if it panics inside [`isolate_unsafe`](panic.md#catching-a-panic), the group isn't dropped, so nobody tells its workers to end or waits for them, and they go on until their work is done.

## Waiting with a lock

A thread that waits for a worker while it has a lock that the worker takes can wait for ever, each for the other. A debug build counts a running worker as a lock that its thread has, and waiting for it as taking that lock, in the same check as [`Lock`](sync.md#locks)'s own. So either the `finish` panics, or, when the worker comes to the lock second, the worker's `take`, which the report then has. Both name the two places, whether or not the two would have met this time.

Give locks back before `finish`.

## What is done by when

| One thread | Another | By then |
| --- | --- | --- |
| `g.start(...)` | The worker's `run` | All the first did before it is done |
| A worker, up to the end of its `run` or its panic | `finish` that returns | All the worker did is done |
| A panicking worker that sets `trouble` | A wait that observes that signal | That worker has reported its panic. Other workers may still be running |
| A worker that ends | A worker after it that `Drain` tells to finish | All the first did is done |
| `g.cancel()`, or `finish` as it tells a worker | A worker whose `Stop` says so | All the first did before it is done |

`close` and `cancel` take effect inside the call, on the thread that has the group, so a `start` after either is refused. `cancel` tells the workers one after another, in the order they were started, and one that isn't looking at its `Stop` hears it when it does.

WebAssembly modules have no threads, so `std.workers` isn't there.

`std.workers` is written in Calx: [std/workers.calx](../../std/workers.calx).
