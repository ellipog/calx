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
| `explore(body, limits) -> Report`, `sample(body, seed, limits) -> Report` | The same, for a program to look at in place of failing a test. `limits` says how many runs, steps in one, milliseconds and bytes of memory a check may take. In it `left_waiting: true` allows threads that still wait as the body ends, and `left_unread: false` doesn't allow messages that nobody took |
| `choose(n) -> usize` | One of `n` numbers, such as which message is lost. A check tries each |
| `point()` | Lets other threads go here. Threads that share memory with `unsafe` and without atomics need one before each use of it |
| `checking() -> bool` | Whether a check runs this thread |
| `with_loop_order(order, f)` | Runs `f` with the iterations of its `parallel for` loops in an order that `order` picks |

## What the answer means

| `Outcome` | |
| --- | --- |
| `Verified` | The body ran in every order that can matter, and none failed |
| `Bounded(n)` | It ran in every one with at most `n` turns away from the plain order, which is what `Limits { turns: some(n) }` asked for. Most mistakes need one or two |
| `Sampled(n)` | It ran in `n` orders at random, and none failed |
| `Failed { why, at }` | One failed |
| `Inconclusive(why)` | It ran into a limit first, so it can't say. `every_schedule` and `random_schedules` fail |
| `Unsupported(why)` | The body isn't one whose order can be chosen, such as one with more than 64 threads, or the system had no more threads to give. They fail then too |

`Verified` is about the body as it's written: with its number of threads, its messages, and nothing from outside that changes.

What a check sees is what threads do through the runtime: starting and joining, queues, `Global`s, atomics, [`std.sync`](sync.md)'s locks, events and words to sleep on, sleeping, reading a clock, and `point`. So a [ring](ring.md), a [stage](stage.md) or a [group of workers](workers.md) can be checked as it is. In a check, time is the check's own: a `sleep` takes no time, and `Instant.now()` gives what the sleeps and waits add up to. Each run starts with every `Global` empty, whatever the program put in it, so the body puts in what it needs.

What it doesn't see:

- **Memory shared with `unsafe`** and no atomics, except at a `point()`. Safe code can't share memory in that way.
- **Weaker orders of memory.** Atomics here happen in one order that every thread sees, whichever order the code asks for. So code that's wrong only because it uses `atomic_load_relaxed` where it needs `acquire` passes.
- **What two iterations of a `parallel for` do at once.** They go one at a time, and safe ones give the same either way. If they take steps that others can see, as an atomic's are, `explore` says it's `Unsupported`, and `sample`, which mixes up their order, says so in what its answer rests on. Threads that `Thread.spawn` starts can do the same work in a check. A loop on a pool goes like any other, on the thread that starts it.
- **What the system sets.** An `Event` of the system's or a library's can't be waited for in a check, and one made outside the body, or a lock, can't be used in it. A check's own events are no objects of the system's.
- **Waking up for no reason**, which a word that's slept on can do. Code that looks at the word again and goes round, as it has to, does the same as if it had been woken.
- **What threads share in some other way**, such as a file, or the number in the name a thread has by itself, which says how many were started before it. Two steps on one of those aren't tried both ways round, unless there's a `point()` before each.
- **How the system runs threads.** Where it stops one between two steps, which it likes better, what runs at the same moment on two processors and how long anything takes aren't tried. All that's tried is which step comes after which.

## Which orders can matter

Two steps of different threads matter to each other if what comes of them depends on which goes first, or if one lets the other go on. An order is skipped if it only swaps steps next to each other that don't, since it leads to the same state. For every two steps that do, and that nothing else in the run puts in order, both orders are tried.

| Step | Matters to |
| --- | --- |
| Sending a message | Taking that message, another send to the same queue, a `next`, `wait` or `wait_for` that finds the queue empty, and the receiver going |
| Taking a message that's there | Any other `next`, `wait` or `wait_for` of the same queue, and the receiver going. Not a later message, nor a sender that goes. For a `wait`, also a sender that was made earlier, since the queue may have been closed until then |
| Finding a queue empty | A send to it and the receiver going, and for a `wait` or a `wait_for`, a sender that's made or goes. Not another that finds it empty |
| `Global<T>.take()`, `put(value)` | Any other of the same `Global` |
| Reading an atomic | One that's written at any of the same bytes. Not another read |
| Writing an atomic, or changing it in one step | Any other use of any of the same bytes |
| Letting go of a `Shared` whose value does something as it's dropped, such as one with a `drop` or a queue in it | Letting go of it in another thread, since the last does that |
| Going to sleep on a word, or a sleep that ends for its time | A store or a change of the word, and any wake on it |
| Waking those that sleep on a word | Any of them going to sleep on it or waking up. Not another wake. Which one `wake_one` wakes is tried each way |
| Taking a `Lock`, trying to, and giving it back | Any other of the same lock |
| Setting an `Event`, resetting it, and waiting for it, alone or with others | Any other of the same event. Not setting it twice |
| `sleep`, a `wait_for` or another wait that ends for its time | Reading a clock. Not each other |
| `point()` | Every other `point()`, and nothing else |
| Starting a thread, joining one, `choose` | Nothing. A thread's steps come after what started it, and a join after the last of them |

A run tells 2,048 places for atomics apart, of 8 bytes each. From there on, one matters to an atomic at any other place. `skip_alike: false` tries every order, and so does `turns`, since the order that's skipped may have fewer turns than the one that stands for it. `tests/std/schedule_queues.calx` and `schedule_sharing.calx` have the number of orders for most of these, and in `schedule_orders.calx`, `schedule_sync_orders.calx` and `schedule_made_orders.calx` small programs made at random of such steps give the same with and without skipping.

A thread that looks again and again until something changes has no end of orders. After 100 steps on end it's another thread's turn, if there's one that can go. Orders in which it would go on all the same are put off until all the others have been tried, so a mistake that's in those is found. Then they're tried too, and the answer is `Inconclusive` once a run takes more than `steps`, or the check more than its other limits. To have an answer, wait on a queue instead, or use `turns`.

A program that doesn't import `std.schedule` pays nothing for this: its runtime is built without it. A library built with `--lib` can't use it, so tests of one go in a file of their own, and neither can a WebAssembly module, which has no threads.
