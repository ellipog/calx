---
title: std.thread
description: Threads that run alongside the program, the Task they run, and the typed queues they talk through.
---

# `std.thread`

Threads that run alongside the rest of a program, and the queues they talk through (D121).

[`parallel for`](../reference/parallel.md) is how Calx makes work faster, and it gives the same result on any number of threads (D21). A thread from `std.thread` is for something else: a service that waits on the network or the disk while the program goes on, such as a server's network and disk threads. What a thread does when depends on timing, so starting one takes [`unsafe`](../reference/unsafe.md), as reading the clock does (D88).

```calx
import std.thread.{Task}

struct Squarer {
    jobs: Receiver<i32>
    out: Sender<String>
}

impl Task for Squarer {
    fn run(own self) {
        while let n = self.jobs.wait() {
            self.out.send("{n} squared is {n * n}")
        }
    }
}

fn main() {
    let jobs = Receiver<i32>()
    var results = Receiver<String>()
    var to_worker = jobs.sender()
    let t = unsafe { Thread.spawn(Squarer { jobs: jobs, out: results.sender() }) }
    for i in 1..=3 {
        to_worker.send(i)
    }
    to_worker.close()
    while let s = results.wait() {
        println(s)
    }
    // out: 1 squared is 1
    // out: 2 squared is 4
    // out: 3 squared is 9
    t.join()
}
```

The worker ends when `wait` gives `none`, once `to_worker` is closed and the queue is empty. Its `out` goes with it, so the loop in `main` ends then too.

## Threads

A thread runs a task: a value whose type implements `Task`, which moves to the new thread. The thread calls the task's `run`, and ends when `run` returns.

| Item | Does |
| --- | --- |
| `interface Task { fn run(own self) }` | What a thread does. `run` owns the task, so the thread owns everything in it |
| `Thread.spawn(task)` | Starts a thread that runs `task.run()`, and gives its `Thread`. Needs `unsafe`. The task's type must be `Send` |
| `t.join()` | Waits for the thread to end, and uses `t` up |
| `sleep(ns)` | Waits `ns` nanoseconds, or a little longer. Needs `unsafe` |
| `set_name(to: str)` | Names this thread, as a [panic's hook](panic.md#what-the-hook-is-given) is told it, and as debuggers and `top -H` show it, as far as the system keeps: 15 bytes on Linux. Its first 31 bytes are kept. Panics inside a `parallel for` |
| `name() -> String` | This thread's name: what `set_name` gave it, `main`, `thread 2` for the second thread `Thread.spawn` started, or `worker 3` for one of `parallel for`'s. Empty on a thread C started. Panics inside a `parallel for` |
| `stopping()` | Whether the [static library](../reference/embedding.md#panics) the thread works for has stopped, by a panic or its host's `calx_shutdown`, since the thread started. Always `false` in a program. Needs `unsafe`, and can't be asked inside a `parallel for` |

Every thread's stack is 8 MiB, the main thread's too, on every system, so a program recurses as deep on Windows, Linux and macOS, and on any of its threads (D135). It's address space: memory is taken only as the stack grows into it. A call that would go past the end [panics](../reference/printing.md#panics), at `<stack>`, as any other bug does.

A `Thread` that's dropped without `join()` carries on by itself, and ends with the program if it hasn't ended before. Memory such a thread still holds when the program ends isn't reported as a leak, since it's still in use.

A panic on any thread ends the whole program, as one on the main thread does. Its message and [stack trace](../reference/printing.md#stack-traces) are the panicking thread's, and everything printed before it is written first. Lines printed from different threads never mix: each `println` is written whole. A program with a [panic hook](panic.md#the-hook) runs it first, on a thread of its own, while the thread that panicked stops and the others keep running.

Which calls each thread is in can be read while they run, with [`std.stacks`](stacks.md), for a program that has to say what it's stuck on.

In a [static library](../reference/embedding.md#panics), a panic goes to the host instead, and ends only the thread it happened on, which `join` then sees end. It stops the library, and its other threads are told: `wait` and `wait_for` give `none` from then on, so a service's loop ends, and `stopping()` turns `true`, for a thread that loops on something else to ask between turns (CLX-407).

```calx
import std.thread
import std.thread.{Task}

struct Ticker {}

impl Task for Ticker {
    fn run(own self) {
        var ticks = 0
        while not unsafe { thread.stopping() } and ticks < 3 {
            unsafe { thread.sleep(1000000) }
            ticks += 1
        }
        println("ticked {ticks} times")
    }
}

fn main() {
    unsafe { Thread.spawn(Ticker {}).join() }    // out: ticked 3 times
}
```

A `parallel for` on a thread that `Thread.spawn` started runs on that thread alone, so services don't compete with the program's own loops for the pool. It gives the same result anyway. `set_workers` panics on such a thread. To run its loops on threads, give it a [`Pool`](pool.md#pools-of-its-own) of its own, and run them with `parallel(pool) for`.

`sleep` is for a thread that does something every so often, such as redrawing a status line each second. It can wait longer than asked, never less. Windows uses a high-resolution timer when available and falls back to whole milliseconds otherwise. The system may still run the thread late. How long it waited depends on the clock, so it takes `unsafe`, as reading the clock does.

## Queues

A queue carries messages of one type, `T`, which must be `Send`. Each message moves into the queue when it's sent, and out when it's taken, so it has one owner the whole way. Messages from one `Sender` come out in the order they went in.

`Receiver<T>()` makes a queue, and gives the end that takes its messages. `sender()` makes an end that sends. Either kind of end can be shared with `share()`, which makes another end of the same queue: several threads can send to one queue, and several can take from it, each taking different messages.

| Item | Does |
| --- | --- |
| `Receiver<T>()` | A new, empty queue of `T`, and its first receiving end. The type can come from the variable's, as in `let r: Receiver<i32> = Receiver()` |
| `r.sender()` | A new end that sends to `r`'s queue |
| `s.send(m)` | Moves `m` into the queue. If every receiving end is gone, `m` is dropped instead |
| `r.next()` | The first message, or `none` at once if there isn't one |
| `r.wait()` | The first message, waiting for one if the queue is empty. Gives `none` once it's empty and every `Sender` is gone, or once the [static library](../reference/embedding.md#panics) it's in has stopped. A thread that waits 2 seconds gives back the memory it keeps for itself ([std.memory](memory.md)) and goes on waiting |
| `r.wait_for(ns)` | As `wait`, but for at most `ns` nanoseconds: `none` if no message came in that time, as well as once every `Sender` is gone. The system may wake it late, never early. Needs `unsafe`, since whether one came in time depends on timing |
| `s.share()`, `r.share()` | Another end of the same kind, for the same queue |
| `s.copy()` | The same as `s.share()`: a copy of a sending end is another end of the same queue |
| `s.close()`, `r.close()` | Drops the end now, as going out of scope would |

`send`, `next`, `wait` and `wait_for` change the queue, so they're called on a `var`, or a `mut` or `own` parameter. A queue grows as messages come, so `send` never waits. One that grew past 256 KiB gives that memory back once its last message is taken.

Since a copy of a `Sender` is another end, a value that holds one copies with it: a struct with a field that sends to a service can be copied, and each copy sends to the same queue. That's how every worker reading one value from a `Shared<T>` can ask one service for what they all want, such as a table made once:

```calx
struct Link {
    to: Sender<i32>
}

fn main() {
    var r = Receiver<i32>()
    let a = Link { to: r.sender() }
    var b = a.copy()
    b.to.send(7)
    var c = a.copy()
    c.to.send(8)
    println("{r.wait()} {r.wait()}")    // out: some(7) some(8)
}
```

Copying a struct also shares a sender inside another field, including a `Sender<T>?` that holds a sender. A [plugin call](plugin.md#what-it-refuses) can only share senders for queues made in its own heap.

`wait_for` is for a service that keeps something only while it's busy, such as a table it works from or a cache, and lets go of it after a while with nothing to do. After a `none`, `wait` tells the two kinds apart: it gives `none` at once if every `Sender` is gone, and waits for the next message if not.

```calx
import std.thread.{Task}

struct Squares {
    jobs: Receiver<usize>
    out: Sender<u64>
}

impl Task for Squares {
    fn run(own self) {
        var table: List<u64>? = none
        loop {
            // Nothing for a second: the table goes, and is made again for the next job.
            var job = unsafe { self.jobs.wait_for(1000000000) }
            if job == none {
                table = none
                job = self.jobs.wait()
            }
            let n = job else return
            if table == none {
                var t = List<u64>()
                var i: u64 = 0
                while i < 1000 {
                    t.push(i * i)
                    i += 1
                }
                table = some(t)
            }
            if let t = table {
                self.out.send(t[n])
            }
        }
    }
}

fn main() {
    let jobs = Receiver<usize>()
    var results = Receiver<u64>()
    var to_worker = jobs.sender()
    let t = unsafe { Thread.spawn(Squares { jobs: jobs, out: results.sender() }) }
    to_worker.send(12)
    to_worker.send(999)
    to_worker.close()
    while let s = results.wait() {
        println("{s}")
    }
    // out: 144
    // out: 998001
    t.join()
}
```

Messages still in a queue when its last receiving end goes are dropped then. Once every end of a queue is gone, its memory is freed.

```calx
fn main() {
    var r = Receiver<String>()
    println("{r.next()}")    // out: none
    var a = r.sender()
    var b = a.share()
    a.send("one")
    b.send("two")
    a.close()
    b.close()
    println("{r.wait()} {r.wait()} {r.wait()}")    // out: some(one) some(two) none
}
```

## What it doesn't allow

- Data every thread reads, such as tables or configuration, goes to each in a [`Shared<T>`](../reference/shared.md): a copy of it is one more owner of the same value, not a second value.
- A `Receiver` and a `Thread` can't be copied: a receiving end is shared on purpose, with `share()`, since its copies would split the messages between them, and a thread is joined once. None of the three are compared, shown or hashed. Each is a handle to something threads share.
- A queue can't be used, and a thread can't be joined, inside a `parallel for`: which iteration's message came first would depend on timing. Writing it in the body is an error, and reaching it from a function the body calls panics, with one thread as with many.
- Threads share no memory: every value has one owner (D76). A task, and every message, must be `Send`, so it holds no pointers, and a generic one needs the bound `T: Send`.

`std.thread` is written in Calx: [std/thread.calx](../../std/thread.calx). The threads and queues are in the runtime, [runtime/calx_thread.c](../../runtime/calx_thread.c), which is linked only into programs that use them.
