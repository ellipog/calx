---
title: std.sync
description: Events and sets of them, stop tokens, waits on a word in memory, and locks whose order a debug build checks.
---

# `std.sync`

What a thread sleeps on until another wakes it, a token that tells threads to stop, and a lock.

Threads share no memory in Calx, and most programs need only the queues of [`std.thread`](thread.md). This is for what's under them: a [ring](ring.md) that a callback of the system's fills, a thread that waits for several things at once, and a device that one thread at a time may use.

```calx
import std.sync.{Event, Stop, WaitSet}
import std.thread.{Task}

struct Worker {
    stop: Stop
    ready: Event
    out: Sender<str>
}

impl Task for Worker {
    fn run(own self) {
        let set = WaitSet.new([self.stop.event(), self.ready.share()])
        loop {
            match unsafe { set.wait() } {
                some(1) => self.out.send("something is ready"),
                _ => break,
            }
        }
        self.out.send("told to stop")
    }
}

fn main() {
    let stop = Stop.new()
    let ready = Event.auto()
    var said = Receiver<str>()
    let t = unsafe { Thread.spawn(Worker { stop: stop.share(), ready: ready.share(), out: said.sender() }) }
    ready.set()
    println("{said.wait()}")    // out: some(something is ready)
    stop.finish()
    println("{said.wait()}")    // out: some(told to stop)
    t.join()
}
```

A thread that waits here sleeps in the system until it's woken or its time is up. Nothing looks again after a while, so a wait costs no processor time however long it is. What a wait gives depends on timing, so it takes [`unsafe`](../reference/unsafe.md), as reading the clock does (D88), and it panics inside a `parallel for`. Times are in nanoseconds, and `FOREVER`, which is what a wait without one has, is no limit.

## Events

An `Event` is something that happens, which threads wait for. It's an object of the system's: a HANDLE on Windows, an eventfd on Linux, and a pipe on macOS and iOS.

| Item | Does |
| --- | --- |
| `Event.manual()` | An event that stays set until `reset`, and lets every thread through until then |
| `Event.auto()` | An event that lets one thread through each time it's set. Setting it twice before a thread waits lets one through, so a thread it wakes looks for all there is to do |
| `Event.given(object: u64)` | An object something else made and sets, such as an audio stream's event: a HANDLE on Windows, and elsewhere a file descriptor, which counts as set while it can be read. It isn't closed, and `set` does nothing to it. Needs `unsafe` |
| `e.share() -> Event` | Another end of the same event, for another thread or a `WaitSet` |
| `e.set()`, `e.reset()` | Sets it, and takes that back. Neither waits |
| `e.wait(ns) -> bool` | Waits until it's set, and gives whether it was before the time was up. With 0 it only looks. Needs `unsafe` |
| `e.object() -> u64` | The system's object, for a library that sets it or waits for it. It's closed once the last end is gone |
| `WaitSet.new(events: own List<Event>)`, `set.len()` | Events to wait for together, from 1 to 63 of them, and how many there are |
| `set.wait(ns) -> usize?` | Waits until one is set, and gives its place in the list, or `none` when the time is up. With several set it's the first, and the others stay set for the next wait. Needs `unsafe` |

## Stopping

A `Stop` tells the threads that hold an end of it to stop. It can't be taken back.

| Item | Does |
| --- | --- |
| `Stop.new()`, `s.share()` | A new one, and another end of the same one |
| `s.finish()` | Asks the threads to finish what they've taken on, and then end |
| `s.cancel()` | Asks them to end now. It counts after `finish` too |
| `s.is_told()`, `s.is_cancelled()` | Whether it says either, and whether it says to end now. Each is one load, so a loop can ask on every turn. Both are `unsafe`, since the answer depends on timing |
| `s.wait(ns) -> bool` | Waits until it says something. A thread that does something every so often waits here instead of sleeping, so it ends at once. Needs `unsafe` |
| `s.event() -> Event`, `s.cancel_event() -> Event` | The events that are set once it says something, and once it says to end now, for a `WaitSet` |

Nothing stops a thread from outside. One that never looks at its `Stop` goes on.

## Words

`wait_word(word: *u32, seen: u32, ns) -> bool` sleeps while the number at `word` is `seen`, and `wake_one(word)` and `wake_all(word)` wake one thread that sleeps there, and all of them. All three need `unsafe`. This is `WaitOnAddress` on Windows, a futex on Linux, `__ulock_wait` on macOS and `os_sync_wait_on_address` on iOS. A thread changes the number first and wakes second:

```calx
import std.sync.{wait_word, wake_all}
import std.thread.{Task}

struct Opener {
    door: usize
}

impl Task for Opener {
    fn run(own self) {
        unsafe {
            let door = self.door.to_ptr<u32>()
            door.atomic_store_release(1)
            wake_all(door)
        }
    }
}

fn main() {
    var words: List<u32> = [0]
    unsafe {
        let door = words.as_mut_ptr()
        let t = Thread.spawn(Opener { door: door.addr() })
        while door.atomic_load_acquire() == 0 {
            _ = wait_word(door, 0)
        }
        println("open")    // out: open
        t.join()
    }
}
```

A wait can end for no reason, so it goes in a loop that looks at the number again. `true` means it was woken, or that the number was another one already, and `false` that the time was up.

## Locks

A `Lock` is had by one thread at a time. There's nothing in it, since threads share no memory: it's for what's outside, such as a device, a file two threads write to, or a C library that only one thread at a time may call.

| Item | Does |
| --- | --- |
| `Lock.new(name: str)`, `l.share()` | A lock that's free, which a debug build's messages call `name`, and another end of the same one |
| `l.take() -> Held` | Waits until no thread has it, and takes it. Needs `unsafe` |
| `l.take_brief() -> Held` | The same, for a lock that's only ever held for a few steps that can't panic. It differs [in a library](#in-a-library) alone. Needs `unsafe` |
| `l.try_take() -> Held?` | Takes it if no thread has it. Needs `unsafe` |
| `h.give()` | Gives it back. So does the end of the `Held`'s scope |
| `check_globals()` | Has a debug build check the order [`Global`](memory.md)s are taken in too, from here on: one is a lock from `take` to `put` |

Two threads that each have a lock and wait for the other's wait for ever, and that may take months to happen. A debug build notes in which order locks are taken, and panics at the first `take` that goes against it, whether or not another thread is there to get stuck with. The message names both places:

```text
`disk` is taken here with `files` held since main.calx:20:17, but `files` was taken at main.calx:12:17 with `disk` held since main.calx:11:17: each could wait for the other for ever
```

A longer way round, through three locks or more, is found as well, and so is a thread that waits for a worker of a [group](workers.md) with a lock that the worker takes. A release build checks only that a thread doesn't take a lock it has already, which panics in both.

[`calx analyze`](../reference/command.md#finding-what-costs-time) finds many of these without running the program.

`try_take` never waits, so it's never against the order. A `Held` can't go to another thread.

## What is done by when

| One thread | Another | By then |
| --- | --- | --- |
| `e.set()` | A wait on `e` that finds it set | All the first did before `set` is done |
| `s.finish()` or `s.cancel()` | A check that reads the bits set by that call, or a wait that observes its signal | All the first did before that call is done |
| Stores a word with release | `wait_word` that finds the new number, or a load with acquire after it | All the first did before the store is done |
| The end of a `Held` | The next `take` or `try_take` that has the lock | All the first did with the lock is done |

`finish` and `cancel` publish the stop bits with an atomic update before setting the events. Seeing an earlier request to finish doesn't tell you that a later cancellation has happened. Check `is_cancelled()` or wait on `cancel_event()` for that. A `Held` releases the lock when it clears the lock word. An event's `set` takes effect when the system signals the event. A successful wait on an automatic event consumes the signal at the moment it lets the thread through. No other thread gets through on that signal.

## In a library

A thread of a [static or shared library](../reference/embedding.md) that waits in any of these is woken when the host calls `calx_shutdown`. Its wait gives what it gives when the time is up, and so does every one after it, at once, so a loop that waits looks at `stopping` of `std.thread` too, or gets out when a wait without a limit gives `false`.

A thread that waits for a `Lock` goes on waiting, since the thread that has it gives it back as it ends. A thread that panics doesn't, so once one of the library's threads has panicked, before the library stopped or after, `take` panics rather than wait, and that ends the thread. `take_brief` waits all the same, since no thread panics with a lock that's only taken with it.

WebAssembly modules have no threads, so `std.sync` isn't there.

`std.sync` is written in Calx over the runtime: [std/sync.calx](../../std/sync.calx) and [runtime/calx_sync.c](../../runtime/calx_sync.c).
