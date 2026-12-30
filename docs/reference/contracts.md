---
title: Contracts
description: Functions held to what they may do - no allocation, waiting, hidden copies, panics or unbounded loops - checked through every call they make.
---

# Contracts

Some functions run where a pause can be heard or seen: a sound callback, the thread that takes frames, a packet handler. Whether one can allocate, wait for a lock or go round a loop for ever is spread over everything it calls. A contract says what a function may not do, and the compiler checks it through all of that:

```calx
struct Mixer {
    sounds: List<List<f32>>
    at: usize
}

@realtime
fn fill(m: mut Mixer, out: mut [f32; 4]) {
    for x in mut out {
        x = 0.0
        for sound in m.sounds {
            if m.at < sound.len() {
                x += sound[m.at]
            }
        }
        m.at += 1
    }
}

fn main() {
    var m = Mixer { sounds: [[0.5, 0.5], [0.25]], at: 0 }
    var out: [f32; 4] = [0.0; 4]
    fill(mut m, mut out)
    println("{out}")    // out: [0.75, 0.5, 0.0, 0.0]
}
```

A call that breaks it is an error where it does, however far that is from the function:

```calx
fn note(log: mut List<i32>, n: i32) {
    log.push(n)    // error: this can allocate memory, and `turn` is `@realtime`
}

@realtime
fn turn(log: mut List<i32>, n: i32) {
    note(mut log, n)
}

fn main() {
    var log: List<i32> = []
    turn(mut log, 1)
    println("{log}")
}
```

The error's notes name each call on the way, `turn` calling `note` here, and something to do instead. `calx check --json` [gives editors](command.md#errors-for-editors) the same.

## What each one means

| On a function | It, and all it calls, can't |
| --- | --- |
| `@no_alloc` | allocate memory, or make a block of it bigger. Giving memory back is fine |
| `@no_blocking` | wait: for a lock, another thread, a queue, a file, the network, the terminal, another program, or the system's random numbers. Starting a thread counts, and so do allocating and giving memory back, as the allocator has locks |
| `@bounded` | go round a loop with no [bound that shows](#loops), wait in a busy loop, or call itself, directly or through others. Waiting for the allocator's lock is for `@no_blocking` to refuse |
| `@no_hidden_copies` | copy a value that owns memory, or an array or struct over 64 bytes, where no `.copy()` in the function itself shows it. Nor can it copy on a device, read back from one or hand a resource over, which C functions [say of themselves](#c-functions) |
| `@no_panic` | panic: an index that's checked, a division, `!`, `assert`, and allocating, which panics when there's no memory. A stack that's full and a [plugin](../std/plugin.md)'s budget that runs out can stop any function, and aren't counted, nor is a host that stops its plugin |
| `@realtime` | do any of what `@no_alloc`, `@no_blocking` and `@bounded` say, or read the environment, use what the whole program shares, such as a [`Global`](../std/memory.md#global), or read back from a device |

`@realtime` refuses more than `@no_alloc`, `@no_blocking` and `@bounded` do together, so what it calls is checked for the rest even when it has all three, and a C function has to be [said](#c-functions) to be `realtime`. A function can have several: `@realtime` allows panics and copies that take no memory, so add `@no_panic` or `@no_hidden_copies` to refuse those too. They're checked wherever the function is called from, and also when nothing calls it. On a function of an [interface](interfaces.md), a contract is on every type's version of it, on top of any it has of its own.

- **Reading a clock is allowed** in all of them, since it's quick and waits for nothing. The one exception is [`ThreadClock`](../std/time.md), whose first use can spin while it measures the processor's rate, so `@no_blocking`, `@bounded` and `@realtime` refuse it.
- **Atomics are allowed**, but a loop that tries again until one works has no bound, whether the atomic is in the loop or in a function it calls. In an unbounded loop the compiler treats a load or the result of an atomic update as a possible retry, including through closures, interface methods and iterators. A store or an update whose result is explicitly discarded with `_ =` can just record progress. Use a fixed number of attempts when checking a result. A function that calls itself counts the same when it, or what it calls, looks at an atomic, even if it only goes through a tree: look at the atomic before or after instead.
- **Waking another thread is allowed**: setting an [`Event`](../std/sync.md), `wake_one`, or a ring's `wake`. It calls the system, which takes a moment, and waits for nothing. That's how a function that can't wait tells a thread that can.
- **A panic is allowed**, except by `@no_panic`. The compiler leaves out the work of making the message inside `panic(...)`, unless a `try` can leave the function first. Making a message in an earlier statement still counts, even in a helper that returns `never`.
- **A name in a pattern counts as a copy** when it takes a value over 64 bytes out of one that stays, as `if let m = held` does, and so does an element that `get`, `last`, `find` or `extend` copies. What a call has just made is moved.
- **Text made with `"{x}"`** isn't a hidden copy, as the braces show it. It does allocate.
- **A short list literal is allowed** where nothing keeps it, as in `total([a, b])`, since [it takes no memory](lists.md#in-c). A list that's returned, kept or pushed to does.
- **Types count.** A generic function is checked for each type it's used with, so the same one can be fine for `i32` and not for `String`. A closure's work is its caller's, and so is a `drop`'s, where the value ends.

## What isn't known is refused

A contract holds only if everything the function reaches is known. So these are errors in a function with one:

- **A function value**, such as a field of type `fn(i32)`, since any function could be in it. One that's only ever a function named in the same place is known. Take a closure with a [generic](closures.md) parameter instead, which is checked for each closure it gets.
- **A `dyn`** can be any type in the program that has the interface, so all of them count. In a library made with `calx build --lib`, the program that opens it may have more, so a `dyn` isn't known there.
- **A function found in a [`Library`](libraries.md)** while the program runs.
- **A C function**, unless its declaration says what it does. The compiler knows `memcpy`, `memmove`, `memset`, `memcmp` and `strlen` without one.

### C functions

Nothing can check what C does. `@assume` on a declaration says it, and why it's true:

```calx
@assume(realtime, no_panic, reason: "C11 7.22.6.1: it only does arithmetic")
extern "C" fn abs(x: i32) -> i32

@realtime
fn distance(a: i32, b: i32) -> i32 {
    return unsafe { abs(a - b) }
}

fn main() {
    println("{distance(3, 10)}")    // out: 7
}
```

It takes the contracts' names, and these, for what a function does that its callers then do too:

| Name | The C function |
| --- | --- |
| `copies` | copies a buffer |
| `copies_on_device` | has a device, such as a graphics card, copy |
| `reads_back` | reads from a device, which can wait for it |
| `transfers` | gives a resource to another device, queue or program |

A function given to a C function counts as called by it. One that C gets another way, such as in a struct, is for the reason to cover.

On an `extern "C"` block it's for each function in it, which then can't have one of its own. The reason is required and can't be blank. Only a declaration can have it: an [attribute](attributes.md) can't write it, and a build with `--safe-only`, or a plugin that isn't trusted, refuses it. No other attribute makes anything known, whatever it's called. A module that imports a library's attribute by the name of a contract gets the library's, which checks nothing.

## Loops

`@bounded` takes a loop when its end can be seen:

- `for` over a range, or over the elements of a collection.
- `while` that compares a local whole number with something the loop doesn't change, and takes it a constant step nearer on every turn, such as `while i < n` with `i += 1`. The condition can have more to it, with `and`, as long as it leaves the counter and bound alone. A step in each branch counts, including a step before a `continue`. A turn can take several steps, as long as the furthest it can go doesn't pass the end of the number's type.

It refuses `loop`, `while let`, a range with no end, a `for` over a type's own `next`, and a `while` whose number could go past the last of its type and start again, as `while i <= n` does when `n` is the greatest there is, or that steps in a loop inside it. One whose number, or what it's compared with, is also reached through a pointer or changed by a closure is refused too. Go over a range that's surely long enough, and `break`:

```calx
@bounded
fn halvings(n: u32) -> i32 {
    var x = n
    for turn in 0..32 {
        if x == 0 {
            return turn
        }
        x /= 2
    }
    return 32
}

fn main() {
    println("{halvings(1000)}")    // out: 10
}
```

Some functions of the standard library have such a loop too, and are refused. A [`Random`](../std/random.md) draws again in rare cases, with no limit on how often, in `below`, `range`, `index`, `normal`, and `shuffle`, `pick` and `sample`, which use them.

A bound isn't a small one. `for x in xs` ends after `xs.len()` turns, however many that is.

## Which part of a program

A contract is about the calls of the function that has it, from when it starts until it returns:

- **Setting up** isn't covered. Make lists with their room, start threads and read the environment first, in functions with no contract.
- **Running** is, whatever the function returns.
- **Failing** is: the ways that end in `fail`, and those `try` passes on, are held to it as the others are.
- **Panicking** isn't, except by `@no_panic`. A panic ends the program, or the call that [`isolate`](../std/panic.md#catching-a-panic) or a plugin's host made, and it allocates and writes.
- **Shutting down** isn't. A value the function takes as `own` ends in it, so that's counted. One it's lent ends elsewhere.

## What was checked, and what wasn't

`calx effects --contracts` says what each function of a file can do and through which calls, and for one with a contract, what was checked, what was assumed, by whom and why, and what's left to the system or a driver:

```text
$ calx effects --contracts mixer.calx
fill
    can panic
    checked: realtime
    assumed: `meter_level` is realtime: the device's guide, 4.2 (mixer.calx:3)
    not checked: what `meter_level` does, and how long it takes
keep
    can allocate memory
    can wait for a lock
    can give memory back
    can panic
    can ask the system for something
    not checked: what the system does when it's asked for something
main
    can allocate memory, through keep
    ...
```

A function that breaks its contract is listed too, though `calx check` and a build refuse it. With `--json` it's a line of JSON for each function. `calx effects --runtime` prints what the compiler takes each of the runtime's own functions to do, which every contract rests on.

## What no contract proves

- **Deadlines.** No contract says how long anything takes. The system can stop a thread at any point, for as long as it likes. Memory that hasn't been touched, or has been put on disk, takes a trip to the system when it's used. Caches, the processor's clock and other programs do the rest. A function with every contract can still be late. Measure it, on the machine it's for.
- **That a wait can't happen elsewhere.** A lock the function doesn't take can still hold up the thread that feeds it.
- **What `@assume` says.** If the C function changes, nothing notices.
- **That a bound is small enough**, or that an answer is right.
- **What a driver does** on a call that's allowed, nor what the system does.
- **Anything about code that runs at the same time.** Contracts don't look for races.

[std.probe](../std/probe.md) counts allocations, locks and waits as they happen, without asking the compiler, so a test can check that a function held to a contract does what it says.

## In builds

Contracts are checked by `calx check` and by every build, and change nothing in the program: its C is the same without them. A program that has any is checked whole each time it changes, so a module or a package that starts to allocate is refused by the next build, whether or not the rest was built before.

A contract speaks of the function as a program of its own has it. In one that uses [`std.schedule`](../std/schedule.md), each step a thread takes that others can see waits for its turn.
