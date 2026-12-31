---
title: std.plugin
description: Run a plugin's code in a heap of its own, with a budget of ticks, so a call that panics or runs too long stops alone and everything it allocated is freed.
---

# `std.plugin`

A plugin's call runs in a heap of its own. While it runs, every allocation on its thread comes from that heap. When it panics, the panic comes back as an error, as [`isolate`](panic.md#catching-a-panic) gives it, and the heap is reset: every block the call made is freed at once, without dropping a value, so nothing it left half changed is read or freed again. The program and its other threads go on (CLX-74). Code built with `--fuel` also counts ticks, so a call that loops or recurses for good runs out of its budget and stops the same way (CLX-6). A [plugin library](#plugin-libraries), which `calx build --plugin` builds, runs the same way inside a call once the program binds it (CLX-623).

```calx
import std.plugin.{Heap}

struct Entity {
    name: String
    tags: List<String>
}

// A handler with a bug: it reads one past the end of what it made.
fn handle(n: usize) -> usize {
    var es = List<Entity>()
    for i in 0..n {
        es.push(Entity { name: "e{i}", tags: ["a{i}", "b{i}"] })
    }
    return es[n].tags.len()
}

fn main() {
    let h = Heap.new()
    let n: usize = 3
    match h.run(|| handle(n)) {
        ok(tags) => println("{tags} tags"),
        err(e) => println("{e}"),    // out: panicked: index 3 is out of bounds for length 3
    }
    println("{h.used()} bytes left")    // out: 0 bytes left

    let names = h.run(|| {
        var out = List<String>()
        for i in 0..3 {
            out.push("n{i}")
        }
        out
    })!
    println("{names}")    // out: [n0, n1, n2]
}
```

## Items

| Item | Does |
| --- | --- |
| `Heap.new(limit: usize = 0) -> Heap` | A heap that holds up to `limit` bytes, rounded up to a MiB, or the [platform maximum](#memory) for 0. Panics when all reserved slots are in use or the system can't provide the memory |
| `h.run(f: F, fuel: i64 = -1) -> O ! Stop` | Runs `f` in the heap with `fuel` ticks and gives back a copy of what it gives, made outside the heap. The heap is reset after each call, so each one starts with it empty |
| `h.used() -> usize`, `h.peak() -> usize`, `h.limit() -> usize` | The bytes its blocks hold now, the most they've held at once, and the bytes it can hold |
| `Slots.start(heap: Heap, f: F, fuel: i64 = -1) -> Slots? ! Stop` | Runs a load function that returns `bool`. Only `true` publishes the [registration slots](#registration-slots) |
| `slots.run(heap: Heap, f: F, fuel: i64 = -1) -> O ! Stop` | Like `heap.run`, with read-only access to the loaded instance's slots |
| `Instance.start(init: F, limit: usize = 0, fuel: i64 = -1) -> Instance<S> ! Stop` | A plugin that keeps state `S`, made by `init` in a heap of its own, whose calls each get `fuel` ticks ([below](#instances)) |
| `inst.call(input: I, f: fn(mut S, I) -> O) -> O ! Stop` | Runs `f` on the state and `input` in the instance's heap, and gives back a copy of what it gives |
| `inst.read(input: I, f: fn(S, I) -> O) -> O ! Stop` | The same, for an `f` that only reads the state ([below](#reading-the-state)) |
| `inst.stopped() -> bool`, `inst.used() -> usize` | Whether a call stopped it, and the bytes its heap's blocks hold |
| `Stop` | Why a call gave no result: `Panicked(Panic)`, `OutOfFuel(Panic)`, or `Stopped`, for an instance that had stopped already. It shows as `panicked: MESSAGE`, `out of fuel: MESSAGE` or `stopped` |
| `memory() -> (usize, usize)` | The bytes all plugin heaps have taken from the system, and how many heaps there are |
| `unsafe { bind(lib) } ! String` | Gives the plugin library `lib`, a `CLibrary`, this program's runtime, before its `calx_init` ([below](#plugin-libraries)) |

Dropping a `Heap` or an `Instance` frees its heap and gives its range back. `f` and `init` are closures that only read what they capture, with no `unsafe`, or functions ([below](#what-it-refuses)).

A heap that's full panics at `<memory>`, as `the plugin's heap is full: it holds 1 MiB`, and the call gives that as `Stop.Panicked`, so one plugin can't take the program's memory.

## Instances

An `Instance` keeps a plugin's state in its heap from one call to the next. A call that panics or runs out of fuel stops it: its heap is reset, its state is gone, and later calls give `Stop.Stopped`. Other instances go on.

```calx
import std.plugin.{Instance, Stop}

struct Scores {
    names: List<String>
    points: List<i64>
}

fn add(s: mut Scores, name: String) -> i64 {
    s.names.push(name.copy())
    s.points.push(i64.wrap(name.len()))
    var total: i64 = 0
    for p in s.points {
        total += p
    }
    return total
}

fn cheat(s: mut Scores, at: usize) -> i64 {
    s.points[at] = 100
    return s.points[at]
}

fn main() {
    var a = Instance.start(|| Scores { names: [], points: [] })!
    var b = Instance.start(|| Scores { names: [], points: [] })!
    println("{a.call(String("ann"), add)!}")    // out: 3
    println("{a.call(String("bob"), add)!}")    // out: 6
    if let err(e) = a.call(12, cheat) {
        println("{e}")    // out: panicked: index 12 is out of bounds for length 2
    }
    println("{a.stopped()} {a.used()}")    // out: true 0
    if let err(Stop.Stopped) = a.call(String("cy"), add) {
        println("a has stopped")    // out: a has stopped
    }
    println("{b.call(String("dee"), add)!}")    // out: 3
}
```

- `f` is a function, not a closure, so all it can change is the state. What it keeps in the state is made in the heap, as a copy of what it read from `input`.
- What `start`, `call` and `read` give back is copied out of the heap, as `run`'s is, so it's the program's.
- `Instance.start` gives `Stop` when `init` panics, and its heap is freed.

### Reading the state

`read` runs a function that takes the state without `mut`, so it can't change it:

```calx
import std.plugin.{Instance, Stop}

struct Scores {
    names: List<String>
    points: List<i64>
}

fn add(s: mut Scores, name: String) -> usize {
    s.names.push(name.copy())
    s.points.push(i64.wrap(name.len()))
    return s.names.len()
}

fn points(s: Scores, name: String) -> i64 {
    for i in 0..s.names.len() {
        if s.names[i] == name {
            return s.points[i]
        }
    }
    return -1
}

fn name_at(s: Scores, at: usize) -> String {
    return s.names[at].copy()
}

fn main() {
    var a = Instance.start(|| Scores { names: [], points: [] })!
    _ = a.call(String("ann"), add)!
    _ = a.call(String("bobby"), add)!
    println("{a.read(String("bobby"), points)!}")    // out: 5
    println("{a.read(1, name_at)!}")    // out: bobby
    if let err(e) = a.read(7, name_at) {
        println("{e}")    // out: panicked: index 7 is out of bounds for length 2
    }
    if let err(Stop.Stopped) = a.read(String("ann"), points) {
        println("a has stopped")    // out: a has stopped
    }
}
```

- A read runs in the instance's heap with its fuel, as a call does, and what it allocates there is freed when it returns.
- `read` still takes the instance as `mut`: a read that panics or runs out of fuel resets the heap the state is in, so it stops the instance as a call would.
- `f` can only give back a copy of what it read from the state, such as `s.names[at].copy()`, which is copied out of the heap. The checker refuses `return s.names[at]`, as it does for any view.

## Fuel

A program built with [`--fuel`](../reference/command.md#options) counts a tick at the end of each pass of a loop and at the start of each function. A call's `fuel` is how many ticks it may run. One that runs out panics at `<budget>`, as `the code ran past its budget of 50000 ticks`, and the call gives `Stop.OutOfFuel`, with its heap reset.

```calx
// flags: --fuel
import std.plugin.{Heap, Stop}

fn spin() -> usize {
    var names = List<String>()
    var i: u64 = 0
    loop {
        i += 1
        names.push("name {i}")
        if names.len() > 1000 {
            names.clear()
        }
    }
}

fn count(n: u64) -> u64 {
    var total: u64 = 0
    for i in 0..n {
        total += i
    }
    return total
}

fn main() {
    let h = Heap.new()
    if let err(Stop.OutOfFuel(p)) = h.run(spin, fuel: 50000) {
        println(p.message)    // out: the code ran past its budget of 50000 ticks
    }
    println("{h.used()} bytes left")    // out: 0 bytes left
    println("{h.run(|| count(1000), fuel: 2000)!}")    // out: 499500
}
```

(`// flags: --fuel` builds this page's example with `--fuel`, for the docs' tests.)

- A `fuel` of -1 gives the call no budget of its own: it runs on what its thread has, which is no limit unless a host gave the thread a budget. A call inside another call gets the smaller of its own budget and what's left of the outer one, and what it spends comes off the outer one.
- Code inside the call can't catch `<budget>`: an `isolate` inside it doesn't, so the call's own catch always gets it.
- A `for` over a range, a list or an array, with no `break`, `continue`, `return`, `fail` or `try` in it, is charged all its turns as it starts, which keeps the loop as fast as it is without `--fuel`. It runs out at the same count as one tick a turn would, only before its first turn rather than during the last.
- The runtime's C, such as its allocator, counts no ticks of its own, however long a call into it runs.
- Only code built with `--fuel` counts ticks. A plugin library is always built with it, even when the host counts none. `--lib`, `--staticlib` and `--cdylib` don't take it.

### Interrupting native calls

Build a native library with `calx build --plugin --plugin-interrupt` to let its host stop it independently of fuel. The host calls `unsafe { set_interrupt(flag) }` on the calling thread before invoking the plugin, then restores the returned pointer after the call is caught or returns. A null pointer disables live interrupts. The flag must remain valid throughout the call, and another thread may set it with an atomic store. The plugin looks at the flag once in 256 [ticks](#fuel), counted from the start of each bound call, and once in 256 turns of a loop charged as it starts, which goes in batches of so many. A nonzero flag stops the call through the existing budget catch. Looking spends no fuel, and a tick costs the plugin what it costs one built without `--plugin-interrupt`: a decrement, and one comparison that finds both a look that's due and fuel that's gone.

For recording, attach a two-cell `u64` buffer with `set_interrupt_position` before the call and restore the previous pointer afterward. Initialize both cells to zero. An interruption writes which look it was to the second cell, counted from 1. For replay, put that count in the first cell and clear the second. The plugin stops at the same look without reading the flag. Replay needs the same plugin build and inputs.

For live timing, attach a separate two-cell `u64` buffer with `set_interrupt_timing` and restore the previous pointer after the call. Clear both cells before each call. The guest writes when it observes the interrupt into the first cell; the host writes when the call's heap reset finishes into the second. Both times are monotonic nanoseconds. Replay and plugins built against a runtime without timing support leave the buffer untouched.

### The stack

Build the host with `calx build --plugin-stack host.calx` to leave 512 KiB for the runtime's C without counting ticks. During a plugin call, a Calx function that starts within that reserve panics at `<stack>`. If no inner `isolate` catches the panic, the call returns `Stop.Panicked` and resets its heap. `--fuel` and `--plugin` already include this check.

The check compares the frame address with the thread's stack floor at function entry throughout the host, including indirect calls and callbacks. It costs a comparison even outside plugin calls, where the floor is zero. It doesn't limit loops, check separately compiled C code or catch arbitrary faults. A single large frame can overflow before its entry check runs.

With neither option, the host pays no entry check. A stack overflow in Calx code is caught as `isolate` catches it, but one in the runtime's C, such as in the allocator, ends the program.

### Cost

Release builds on x86-64 Linux:

| Loop | Without `--fuel` | With `--fuel` |
| --- | --- | --- |
| Collatz steps for 1 to 3 000 000, a `while` loop that ticks each turn | 350 ms | 336 ms |
| `xs[i] = xs[i] * 3 + r` over 4096 elements, 200 000 times, a `for` loop charged as it starts | 55 ms | 58 ms |
| `fib(36)`, a tick and a stack check in each of its 48 million calls | 27 ms | 50 ms |

A tick is a decrement and a branch on a thread-local counter, which costs little next to a loop's own work. A `for` loop that would tick each turn instead couldn't be turned into vector instructions, which is why such a loop is charged as it starts. A function's tick and stack check cost about half a nanosecond a call, which shows in a tiny function called millions of times.

A [plugin library](#plugin-libraries) always ticks. In a shared library, each function also looks up where its thread's counter is as it starts, which costs more in calls than in loops. The same code built with `--cdylib`, which doesn't tick, and with `--plugin`, called inside `Heap.run` by a program that bound it:

| Loop | `--cdylib` | `--plugin` |
| --- | --- | --- |
| Collatz steps for 1 to 3 000 000, a `while` loop that ticks each turn | 321 ms | 409 ms |
| `fib(36)` | 25 ms | 60 ms |

## Plugin libraries

A library [`calx build --plugin`](../reference/embedding.md#standalone-plugins-plugin) built is built with `--fuel`, and has a runtime of its own. `bind` gives it this program's, through the `bind` in the descriptor its `calx_plugin_info` gives, before the library's `calx_init`. Then a call into it made inside `Heap.run` or an `Instance`'s call runs as the program's own code would there:

- Its ticks come off the call's fuel, so `fuel` limits it, and a loop in it that never ends runs out. An `isolate` in the library can't catch that.
- Its functions check the call's stack, so its recursion stops at `<stack>`.
- What it allocates is in the call's heap, so the heap's limit holds, and a reset frees it.
- When it panics or runs out of fuel, the call gives `Stop`, with the library's trace and context, then the program's, and the library goes on.

```calx
// plugin: spin.calx
// file: main.calx
import std.c.{CLibrary}
import std.env.{args}
import std.plugin.{Heap, Stop, bind}

// The call into C, which needs `unsafe`, so a plugin's call makes it through a function.
fn call(f: extern "C" fn(i64) -> i64, n: i64) -> i64 {
    return unsafe { f(n) }
}

fn main() {
    let lib = unsafe { CLibrary.open(args()[0].copy())! }
    unsafe { bind(lib)! }
    let start = unsafe { lib.symbol("calx_init").to_fn<extern "C" fn()>() }
    let sum = unsafe { lib.symbol("sum").to_fn<extern "C" fn(i64) -> i64>() }
    let spin = unsafe { lib.symbol("spin").to_fn<extern "C" fn(i64) -> i64>() }
    unsafe { start() }
    let h = Heap.new()
    println("{h.run(|| call(sum, 1000), fuel: 2000)!}")    // out: 499500
    if let err(Stop.OutOfFuel(p)) = h.run(|| call(spin, 0), fuel: 50000) {
        println(p.message)    // out: the code ran past its budget of 50000 ticks
    }
    println("{h.used()} bytes left")    // out: 0 bytes left
}

// file: spin.calx
@export_c
fn sum(n: i64) -> i64 {
    var total: i64 = 0
    var i: i64 = 0
    while i < n {
        total += i
        i += 1
    }
    return total
}

@export_c(on_panic: -1)
fn spin(n: i64) -> i64 {
    var names = List<String>()
    var i = n
    loop {
        i += 1
        names.push("name {i}")
        if names.len() > 1000 {
            names.clear()
        }
    }
}
```

The test suite builds `spin.calx` with `calx build --plugin` and passes its path as the program's first argument.

- `bind` fails for a library that isn't a Calx plugin, one a calx from before CLX-623 built, which has no `bind`, one that can't use this runtime's host table, and one that's started already.
- Outside the program's plugin calls and `isolate`, the library runs on its own heap, and a panic in it stops it until it's started again, as it would [unbound](../reference/embedding.md#panics). It still counts its ticks against the thread's fuel.
- What the library does on threads of its own isn't part of any call. Inside a call it can't start one, as the program's code can't.
- A host that isn't Calx can bind the library to a `calx_host` table of its own, [declared in the plugin's header](../reference/embedding.md#binding-a-plugin-to-its-host), to give its calls a budget.
- Caught plugin panics and fuel stops symbolize `Panic.trace` lazily on first read. Closing a plugin through `CLibrary.close` symbolizes any live unread `Panic` with frames inside that plugin before unloading it, so kept panic reports keep the plugin's frames across reloads. If a plugin's file on disk is overwritten in place while still loaded, read any kept `.trace` first (on Linux, line lookup reads the file at symbolization time).
- [std.plugin.file](plugin-file.md) reads a library's `abi_version`, `struct_size`, `trusted_required` and `fuel` from its file, without opening it.

## Host callbacks

A native program can mark a callback `@export_c(host: true)` (CLX-631). When a bound plugin calls it through its C address inside `Heap.run` or an `Instance` call, the callback allocates in the program's heap. For example, it can copy a message from a plugin pointer into an initially empty list owned by the program. The bytes survive the plugin heap's reset. Don't keep the pointer itself. Growing an existing plugin block doesn't move it into the program's heap.

Only the C entry point switches heaps. A direct Calx call, an ordinary `@export_c` and a call outside a bound plugin keep their usual heap. The checker rejects `host: true` in libraries, including `--plugin` even with `--allow-unsafe`, and on wasm32.

The stack limit and fuel budget stay in force. A host built with `--fuel` charges its own ticks for both ordinary and `host: true` callbacks. If the plugin starts a tighter `Heap.run`, the callback shares that smaller budget. Only ticks actually spent come off the outer balance. Calling a bound plugin back uses the suspended plugin heap, or the inner heap if the host starts a new call. Rebuild older plugins before using a metered host callback: without the live counter and its scope the call panics rather than giving a nested call a fresh budget.

Switching heaps doesn't lift the call's thread restrictions. Both forms of `parallel for` run on the calling thread. `Thread.spawn` and using a queue outside the call's heap still panic.

On return the plugin resumes in its heap. On panic the enclosing catch restores its own heap. If the jump skips a bound plugin call, the runtime reclaims that call's local heaps, including idle ones whose drops were skipped. Heaps owned by a suspended outer call stay alive.

As with `isolate`, a panic doesn't undo host changes or free program allocations the callback abandoned. Jumping past such a callback disables the debug leak check for the program, but a panic confined to the plugin heap doesn't. Bound the amount you copy and validate plugin input before changing host state.

## Registration slots

When a host assigns an integer handle at load time, an `@export_c` callback can read it later without a state parameter. The plugin imports `std.registration`, not `std.plugin`, so the same code builds with `--plugin` and `--target wasm32 --safe-only`.

```calx
// plugin: events.calx
// file: main.calx
import std.c.{CLibrary}
import std.env.{args}
import std.plugin.{Heap, Slots, bind}

fn call(f: extern "C" fn(i64) -> i64, n: i64) -> i64 {
    return unsafe { f(n) }
}

fn main() {
    let lib = unsafe { CLibrary.open(args()[0].copy())! }
    unsafe { bind(lib)! }
    let init = unsafe { lib.symbol("calx_init").to_fn<extern "C" fn()>() }
    let load = unsafe { lib.symbol("load_event").to_fn<extern "C" fn(i64) -> i64>() }
    let event = unsafe { lib.symbol("on_event").to_fn<extern "C" fn(i64) -> i64>() }
    let shutdown = unsafe { lib.symbol("calx_shutdown").to_fn<extern "C" fn() -> i32>() }
    unsafe { init() }
    let heap = Heap.new()
    if let slots = Slots.start(heap, || call(load, 42) == 1)! {
        println("{slots.run(heap, || call(event, 42))!}")    // out: 1
    }
    assert(unsafe { shutdown() } == 0)
}

// file: events.calx
import std.registration.{get, set}

@export_c
fn load_event(handle: i64) -> i64 {
    return if set(0, handle) { 1 } else { 0 }
}

@export_c
fn on_event(handle: i64) -> i64 {
    if let registered = get(0) {
        return if registered == handle { 1 } else { 0 }
    }
    return 0
}
```

- `set(index: u32, value: i64) -> bool` accepts each index from 0 through 255 once during load. It returns false for duplicates, later writes, invalid indices and calls without a registration scope.
- `get(index: u32) -> i64?` reads during load and callbacks. An unset or invalid index, or no current instance, gives `none`. Zero and negative handles are valid.
- Call `Slots.start` once per logical instance, even for two loads of one library. A false result gives `none`. A panic or exhausted budget gives `Stop`. Neither publishes partial registrations.
- Keep the returned `Slots` with the instance. Concurrent `slots.run` calls borrow it and each need a separate `Heap`. A callback panic resets its heap, not the slots. A nested `Heap.run` sees no slots. Returning or panicking restores the outer scope.
- On unload, stop dispatching, wait for callbacks to finish and drop the instance's `Slots`. Start again with a fresh table on reload. The table belongs to the host, not the library or its `calx_shutdown`. It needs no filesystem or persistence permission.

### Host adapters

Native plugins use the optional [`calx_host.registration`](../reference/embedding.md#binding-a-plugin-to-its-host) callback through `bind`. A wasm32 module that uses slots imports `calx.registration(i32, i32, i64) -> i64`. A Calx host can forward it to `std.plugin.registration(op: u32, index: u32, value: i64) -> i64` on the calling thread inside `Slots.start` or `slots.run`.

Other hosts implement the same operations: `0` sets a slot and returns 1 on success, `1` returns 1 if present, and `2` reads its value. Return 0 for all other cases. Check the index and load phase in the host, not just the guest. Only the load call may initialize slots. Discard them on rejection or trap. Give each concurrent wasm worker its own store with the same frozen table or a copy of it. Do not call one store concurrently.

## What it refuses

What a call can reach is only memory, so resetting its heap is enough to undo it. The checker refuses what could hold onto something else, and the runtime refuses the rest:

- `f` and `init` follow [`isolate`](panic.md#what-it-refuses)'s rules: a closure only reads what it captures, and can't use `unsafe`, even inside an `unsafe` block around the call, since its pointers could keep memory the heap frees.
- What a call or a read is given or gives back, and an instance's state and input, can't be or hold a pointer, a `Sender`, a `Receiver`, a `Thread`, a `Library`, an `Arena`, a `Shared` value, a `dyn` value, or a type marked `@handle`, such as a `Heap`.
- A closure can't read a captured value that holds a `Shared`, a `Sender`, a `Receiver`, an `Arena`, an `ArenaList` or a `dyn` value.
- A `Heap` can run one call at a time: calling `run` on a heap from inside its own call, or from two threads at once, panics, as do resetting and freeing a heap while a call is running in it.
- Inside a call, `Thread.spawn` panics, since the thread would outlive the heap. A `parallel for` runs on the call's own thread, one iteration after another, with the result it would have on many.
- A call can only use queues made in its own heap. Even in a host callback, [copying a value that holds a sender](thread.md#queues) shares that sender, so it panics for a host queue even if the callback sends nothing. An optional sender set to `none` has nothing to share. Keep the queue in the host and return the data for the host to send.

```calx
import std.plugin.{Heap}

fn main() {
    let h = Heap.new()
    let names: Shared<List<String>> = Shared([String("a")])
    let n = h.run(|| names.copy().value.len())!    // error: a closure given to a plugin's call can't read `names`
    println("{n}")
}
```

### What it doesn't catch

These end the program, as they do under `isolate`:

- **A panic with one of the runtime's locks held**, such as its allocator's. The lock would stay held. Only running out of memory inside the runtime can panic there.
- **A stack that overflows outside Calx code.** `--plugin-stack` and `--fuel` [reserve space](#the-stack) for the runtime's C but can't recover from an overflow in C.
- **A panic while a panic is being written.**

What a call wrote to a file, a socket or standard output stays written. Handles a call makes itself (files, sockets, processes, or a `Heap` made inside the call) aren't closed when the call panics, since the reset doesn't run drops, so a plugin's call shouldn't hold them.

## Memory

- The first heap reserves a shared range of addresses for up to 1024 heaps of 1 GiB each. On iOS the maximum is 32 heaps of 64 MiB each, and on 32-bit targets it's 16 heaps of 32 MiB each.
- If the range won't fit, the runtime halves the number of slots until it can reserve them or even one slot fails. Each heap keeps its full size limit. Dropping a heap frees its slot for reuse.
- Heaps take memory from the system as they use it. Resetting a heap gives back all it took past its first MiB.
- A debug build still checks at the end that everything was freed, after any number of plugin panics. A heap the program never dropped counts as memory that wasn't.

## In C

The compiler writes each instance of `Heap.run`, `Instance.start`, `Instance.call` and `Instance.read` itself. What it's given goes into a struct on the stack, and the runtime's `cx_plugin_call` runs a function of the instance's under the same catch as [`isolate`](panic.md#in-c): a `setjmp`, the thread's runtime state saved, and a panic written into a buffer and `longjmp`ed back. Then the call copies what `f` gave out of the heap and resets it. The runtime's functions, declared in `calx_rt.h`, are C functions a host can call as they are:

| Function | Does |
| --- | --- |
| `cx_u64 cx_plugin_heap_new(cx_usize limit)` | Makes a heap of up to `limit` bytes, 0 for the platform maximum. Gives 0 when no more can be made |
| `cx_bool cx_plugin_call(cx_u64 heap, cx_i64 fuel, void (*run)(void*), void* arg)` | Runs `run(arg)` with every allocation on the thread taken from `heap`, and `fuel` ticks, or the thread's own for a negative `fuel`. Gives 1 if it returned, or 0 if it panicked or ran out, with the heap reset and the panic kept for `cx_panic_caught` |
| `void cx_plugin_heap_reset(cx_u64 heap)` | Forgets every block in the heap and gives its memory back |
| `void cx_plugin_heap_free(cx_u64 heap)` | Frees the heap and makes its slot available again |
| `cx_usize cx_plugin_heap_info(cx_u64 heap, cx_u32 what)` | Its bytes in use (0), blocks in use (1), bytes taken from the system (2), most bytes in use at once (3), and limit (4) |
| `cx_usize cx_plugin_memory(cx_u32 what)` | The bytes every heap has taken from the system (0), and how many heaps there are (1) |
| `void cx_fuel_set(cx_i64 fuel)`, `cx_i64 cx_fuel_left(void)` | Give this thread `fuel` ticks, or no limit for a negative `fuel`, and read what's left, or -1 for no limit |
| `cx_i32 cx_plugin_bind(const void* descriptor)` | Binds the plugin library whose `calx_plugin_info` gave `descriptor` to this runtime: 0 when it's bound, 1 for a descriptor of another version, 2 for a library without `bind`, 3 when the library refused, as one already started, and 4 when it can't use this runtime's host table |

A bound plugin library calls the program's runtime through a table of its functions, which each of its `@export_c` calls uses as it starts and ends. Its own `cx_fuel` and `cx_stack_floor` take the thread's for the call. The optional `meter` entry lets a host callback reconcile the counters before a nested call. On return only ticks not yet charged come off the thread's budget. Inside a plugin heap, its allocations are the program's, in the heap, and it frees a block in the program's heaps there. A panic in it comes back to a point the call marks with `setjmp` as it starts, where the library's state is put back; the program copies the panic's text, and `longjmp`s to its own point, past the library's C frame. Each active call also gives the program an `abandon` callback and saves its state off the C stack, so if the program jumps past a call (such as on a stack overflow or a panic in a host callback), it calls `abandon` to put the library's state back.

## In other languages

| | Calx |
| --- | --- |
| Wasmtime's fuel, `Store::set_fuel` | `fuel` on `Heap.run` and `Instance.start`, in code built with `--fuel` |
| A WASM instance's linear memory, freed with the instance | A `Heap`, reset after each `run`, or an `Instance`'s, freed when it stops |
| Lua's `pcall` with a memory limit in `lua_Alloc` and a count hook | `Heap.run` with a `limit` and `fuel` |
| Python's `try: ... except Exception:` around a plugin, with `resource.setrlimit` | `Heap.run`, for one call, without limiting the whole process |
