---
title: std.panic
description: What a thread was doing when it panicked, a hook that runs at a panic or crash, and isolate, which catches a panic where nothing outside could be changed.
---

# `std.panic`

A [panic](../reference/printing.md#panics) says where the program was, and its trace which calls got there, but not what the code was working on: which entity, which chunk, which request. A thread says that by pushing a frame of context before a unit of work and popping it after, and a panic prints the frames after its message. A program can also give `on_panic` a hook, which runs on a thread of its own when the program first panics, before it ends, to write a crash report and let threads that save files finish what they were given (CLX-533, CLX-534). And `isolate` catches a panic around code that can't change anything outside it, and gives it back as an error ([below](#catching-a-panic), CLX-535).

`panic` is a built-in name, so the module's items are imported by name, as `import std.panic.{push_context, pop_context}`.

```calx
import std.panic.{pop_context, push_context, push_context_values}

struct Entity {
    id: i64
    health: List<i32>
}

fn tick(e: Entity) {
    println("{e.id}: {e.health[2]}")    // panic: index 2 is out of bounds for length 1
}

fn main() {
    let entities = [Entity { id: 7, health: [20, 18, 3] }, Entity { id: 8, health: [20] }]
    push_context("ticking the overworld")
    for e in entities {
        push_context_values("entity", [e.id, i64.wrap(e.health.len())])
        tick(e)
        pop_context()
    }
    pop_context()
}
// out: 7: 3
```

The frames come after the message, the innermost first:

```text
panic at example.calx:9:32: index 2 is out of bounds for length 1
while: entity 8 1
while: ticking the overworld
	at example.tick(example.calx:9)
	at example.main(example.calx:17)
```

## Items

| Item | Does |
| --- | --- |
| `push_context(what: String)` | Pushes a frame of context, `what`, onto this thread's stack, until `pop_context`. A literal costs nothing, and text made as the program runs, as `"running {command}"`, works too |
| `push_context_values(what: String, values: [i64; N])` | Pushes a frame of `what` and up to 4 numbers, which a hook can read back as numbers. Panics with more than 4 |
| `pop_context()` | Pops the innermost frame. Panics if there's none |
| `context() -> List<Context>` | This thread's frames now, the innermost first, as a panic here would give them |
| `Context` | A frame: `what: String` and `values: List<i64>`. It shows as a panic prints it, `entity 8 1` |
| `on_panic(hook: own H, deadline_ms: u32 = 5000)` | Gives the program `hook`, of a type that implements `PanicHook`, which runs when it first panics ([below](#the-hook)). Needs `unsafe`. A second call panics |
| `interface PanicHook { fn run(own self, p: Panic) }` | What a hook does. `run` owns the hook |
| `Panic` | What the hook is given, and `isolate`'s error: `message`, `location`, `trace`, `thread` and `context` ([below](#what-the-hook-is-given)). It shows as the program printed it |
| `isolate(f: F) -> O ! Panic` | Runs `f`, a closure that only reads what it captures, or a function, and gives its panic back as an error ([below](#catching-a-panic)) |
| `isolate_owned(input: own T, f: fn(own T) -> O) -> O ! Panic` | Runs `f(input)`, which owns `input` from then on, the same way |
| `isolate_unsafe(f: F) -> O ! Panic` | As `isolate`, for a closure that uses `unsafe`. Needs `unsafe` |
| `set_name(to: str)`, `name() -> String` | In [`std.thread`](thread.md): this thread's name, which a panic gives the hook |

## Context

A frame is copied into memory the thread already has: its text, cut to its first 64 bytes where a rune starts, and its numbers. Pushing and popping one is a call and a few stores, with no allocation, so a server can push one for each entity it ticks.

- A thread keeps its 16 innermost frames. Deeper ones are counted, and a panic prints `while: (3 more)` for them.
- A control character in a frame's text, such as a line end, prints as a space, so each frame is one line.
- Inside a `parallel for`, an iteration's frames come first, then those the thread that runs the loop had as the loop started, whichever thread runs the iteration. So a panic prints the frames it would if the iterations ran one after another, as it prints the same trace ([parallel loops](../reference/parallel.md)).
- In a [static library](../reference/embedding.md#panics), a panic's frames come to the host in `calx_panic`'s `context`, a `while:` line each, and an `@export_c` call that panicked leaves the thread's frames as they were when it was called.

## The hook

```calx
import std.panic.{on_panic, Panic, PanicHook, pop_context, push_context, push_context_values}
import std.thread.{Task}

struct Report {
    server: String
}

impl PanicHook for Report {
    fn run(own self, p: Panic) {
        println("{self.server} crashed: {p.message}, on {p.thread}")
        for c in p.context {
            println("  while {c}")
        }
    }
}

struct Ticker {
    counts: List<i32>
}

impl Task for Ticker {
    fn run(own self) {
        push_context("ticking")
        for i in 0usize..4 {
            push_context_values("entity", [i64.wrap(i)])
            println("{self.counts[i]}")    // panic: index 3 is out of bounds for length 3
            pop_context()
        }
        pop_context()
    }
}

fn main() {
    unsafe { on_panic(Report { server: String("lobby") }) }
    let t = unsafe { Thread.spawn(Ticker { counts: [5, 6, 7] }) }
    t.join()
}
// out: 5
// out: 6
// out: 7
// out: lobby crashed: index 3 is out of bounds for length 3, on thread 2
// out:   while entity 3
// out:   while ticking
```

`on_panic` moves the hook to a thread it starts, which waits for the program's first panic, on any thread. Then:

1. The panic is written to standard error, as without a hook, with its frames and its trace.
2. The thread that panicked stops where it is, for good. It doesn't return, unwind or exit, so nothing reads the values it was in the middle of changing.
3. The hook's thread runs `hook.run(p)`. The program's other threads keep running, so the hook can send a thread that saves files one last message and wait for its answer, and that thread finishes the work it was given before it.
4. The program ends when `run` returns, with status 101, as after a panic, or when it calls [`exit`](process.md#this-process), with that status. What was printed is written, the terminal is put back, and the programs it started end with it, as after a panic.

While the hook runs:

- A panic on another thread is written, and that thread stops too. The hook isn't run again.
- A panic in the hook ends the program at once, with 101.
- Returning from `main`, or `exit` on another thread, waits for the hook.
- If the hook hasn't ended the program `deadline_ms` milliseconds after the panic, it's ended then, with 101, whatever the hook is doing: what was printed is written if it can be, and `calx: the panic hook didn't end the program within 5000 ms` goes to standard error.

Without a hook, a panic ends the program as it always has. A program that ends without a panic tells the hook's thread to drop the hook, so a debug build's check for memory that was never freed ([`calx run`](../reference/command.md)) still counts what it holds.

### What the hook may touch

The hook runs while the thread that panicked is stopped part way through its work, and Calx doesn't unwind, so what that thread was changing stays as it was when it stopped: a list with an element taken out, a struct with a field moved away, a value written halfway. The hook is sound because it can't reach any of that:

- **It owns what it uses.** The hook value moved to its thread when `on_panic` was called, so its fields are its own: settings, a server's name, the `Sender`s of the threads it will talk to. Make it with what it will need, before anything panics.
- **It talks to other threads through queues.** A thread that saves files takes its work as messages, which it owns once taken, so what it's writing is whole whichever thread panicked. A message asking it to finish and answer is the way to wait for it. A thread that never answers holds the hook up until the deadline.
- **It doesn't save what the panicking thread was changing.** That thread's world, its maps and lists and the values in them, may be half changed, and the hook can't see them anyway. What it can save is what it, or another thread, was already given whole.
- **It doesn't read memory it shares with a thread through `Shared` or a pointer** in `unsafe` code. A value a thread writes through one may be half written, and a lock the panicking thread held stays held, so the hook would wait for it until the deadline.

After a crash (below), memory itself may be damaged, by C code that wrote where it shouldn't have, so the hook does what it can, and the deadline ends the program if it can't.

### What the hook is given

| Field | Holds |
| --- | --- |
| `message: String` | What went wrong, as `index 3 is out of bounds for length 3`. For a crash, the signal and what it means, as `SIGSEGV, a bad memory access at 0x10` |
| `location: String` | Where: `file.calx:line:column`, or a part of the runtime in angle brackets, as `<stack>` for a stack that overflowed, or `<signal>` for a crash |
| `trace: String` | The calls that got there, innermost first, a line each, as `\tat game.tick(game.calx:12)` ([stack traces](../reference/printing.md#stack-traces)) |
| `thread: String` | The name of the thread that panicked: `main`, `thread 2` for the second thread `Thread.spawn` started, the hook's own counted, or what [`set_name`](thread.md) named it. For a panic in a `parallel for`, the thread that runs the loop |
| `context: List<Context>` | Its frames, the innermost first, then `(N more)` for any it didn't keep |

Each text is cut short to fit what the runtime keeps for it without allocating: 4 KB of message, 16 KB of trace.

## Crashes

On Linux and macOS, once a program has a hook, these signals go to it as a panic at `<signal>` does, rather than ending the program at once:

| Signal | Comes from |
| --- | --- |
| SIGSEGV, SIGBUS | A bad memory access, in C code or `unsafe` Calx: a null or freed pointer, or one past what's mapped. A stack that overflows is a [panic](../reference/printing.md#panics), as it always is |
| SIGILL | An illegal instruction |
| SIGFPE | An arithmetic fault in C code. Calx's own division panics first |
| SIGABRT | `abort()`, as a C library calls it when an assertion fails |

On Windows, an exception nothing handles, such as `EXCEPTION_ACCESS_VIOLATION`, goes to the hook the same way, and so does `abort()`.

A crash is written with what's safe to call in a signal handler, as `panic at <signal>: SIGSEGV, a bad memory access at 0x10` and the thread's frames. Its trace is read the way a panic's is, which isn't safe there, so if that hangs, the deadline ends the program without the hook. Without a hook, these end the program as they always have.

## Catching a panic

A panic is a bug, and it ends the program ([panics](../reference/printing.md#panics)). Calx has no unwinding, so the calls that panicked can leave a value half changed, and dropping it later could free memory twice. That's why a general `catch` isn't sound in Calx. `isolate` catches a panic where it is: around code that can't have changed anything outside it. The code's own values are left as they are, never dropped, and the call gives the panic back as an error, so the program goes on. It's what Python's `try: ... except Exception:` does around a parser of untrusted input.

```calx
import std.panic.{isolate, isolate_owned}

// A parser that trusts its input's first byte, as a bug would.
fn total(bytes: own List<u8>) -> u64 {
    var sum: u64 = 0
    for i in 1..usize(bytes[0]) + 1 {
        sum += u64(bytes[i])
    }
    return sum
}

fn main() {
    let packet: List<u8> = [5, 1, 2]
    match isolate_owned(packet, total) {
        ok(n) => println("total {n}"),
        err(p) => println("bad packet: {p.message}"),    // out: bad packet: index 3 is out of bounds for length 3
    }
    let next: List<u8> = [2, 1, 2]
    println("{isolate_owned(next, total)!}")    // out: 3

    let names: List<String> = ["ann", "bob"]
    let at: usize = 4
    if let err(p) = isolate(|| names[at].len()) {
        println(p.message)    // out: index 4 is out of bounds for length 2
    }
}
```

| Function | Runs |
| --- | --- |
| `isolate(f)` | `f`, a closure that only reads what it captures, or a function, with no arguments. Gives `O ! Panic`, where `O` is what `f` gives back |
| `isolate_owned(input, f)` | `f(input)`, where `f` is a function that takes `input` with `own`. `input` is `f`'s from then on, whether it returns or panics |
| `isolate_unsafe(f)` | As `isolate`, for a closure that uses `unsafe`. It's an `unsafe fn`, so it's called in `unsafe` |

The error is the same `Panic` a [hook](#what-the-hook-is-given) is given: `message`, `location` (`<stack>` for a stack that overflowed), `trace`, `thread`, and `context`, the frames the thread had when it panicked, the innermost first. The frames pushed inside the call are popped as it gives the error back, so the thread's context is as it was before the call. It shows as the program would have printed the panic.

For a caught panic, `trace` is symbolized lazily on its first read (or equality, ordering, hash, move, or mutation) and cached, so caught panics whose `trace` is never read do not pay for DWARF or PDB line lookup. Uncaught panics still symbolize eagerly. When a library is closed through `CLibrary.close` or `Library.close`, any live unread `Panic` whose captured frames lie inside that library is symbolized before the library unloads, so its trace stays intact even if another library loads at the same address. Closing a library directly through C `dlclose` or `FreeLibrary` bypasses this hook, and replacing a loaded library's file on disk without unloading causes a later first read on Linux to read DWARF from the new file (macOS checks the Mach-O UUID and Windows locks loaded DLLs and checks PDB identity), so read `.trace` before overwriting a loaded library file in place.

### What it refuses

The code inside can only change what it made, or what it was given to own. The checker sees to it:

- A closure given to `isolate` can't change or move what it captures, as any closure passed to an `Fn` bound can't ([closures](../reference/closures.md#captures)). One that tries is an error that says to build the value in the closure and give it back, or to move it in with `isolate_owned`.
- It can't use `unsafe`, whose pointers could change anything, even inside an `unsafe` block around the call. `isolate_unsafe` takes one that does: calling it says that the unsafe code leaves what it changes whole wherever it could panic.
- `isolate_owned` takes a function, not a closure, since a closure's parameters are only read.
- A function given to either, such as `isolate(parse_all)`, is safe code, so whatever it changes is its own, or what it was given. One that uses `unsafe` inside must leave what it changes whole wherever it could panic, as it must for a caller in safe code to use it at all.

```calx
import std.panic.{isolate}

fn main() {
    var seen = 0
    let n = isolate(|| {
        seen += 1    // error: a closure given to `isolate` can't change `seen`, which is outside it
        seen
    })!
    println("{n}")
}
```

### What it doesn't catch

These end the program as they would without `isolate`:

- **A panic with one of the runtime's locks held**, such as its allocator's or a queue's. The lock would stay held, and the next thread to take it would wait for good. Only running out of memory inside the runtime can panic there.
- **A stack that overflows outside code compiled from Calx**, such as in the runtime's C, a C library's, or the system's, where a lock may be held or the runtime's own state half changed. One that overflows in Calx code is caught, as many times as it happens, and so is one that ends in a check Calx code makes, such as an index's. A parser that recurses on what it reads should still limit its depth, since where the stack runs out isn't up to it.
- **A panic while a panic is being written**, as in a `Display` that panics inside a panic's message.

### What it leaves

- What the code inside allocated, and the input `isolate_owned` gave it, stay allocated, since dropping a value a panic left half written isn't safe. That includes memory a loop keeps for its next pass ([lists](../reference/lists.md#in-c)). A caught panic is still a bug, so this is bounded: a program that catches one on every packet should count them and stop after a few. A debug build doesn't check for leaks at the end once `isolate` has caught a panic.
- To have what the code made freed instead, run it as a plugin's call, with [`std.plugin`](plugin.md): its allocations come from a heap of its own, which is reset when it panics, and a debug build's leak check stays on.
- What was written to a file, a socket or standard output stays written.
- A `Sender` the input held is never dropped, so its queue's receivers never see it close. Code that's isolated gives back results rather than sending them.

### Threads and loops

- `isolate` catches the panics of the thread it's called on, on any thread, a thread `Thread.spawn` started too.
- A `parallel for` inside gives its panic back to `isolate` once the iterations before it have run, as it does to a program outside, and the loop's threads are ready for the next loop. An `isolate` inside an iteration catches that iteration's panic alone, and the loop goes on.
- Calls nest: a panic comes back to the innermost `isolate` around it.
- In a [static library](../reference/embedding.md#panics), a panic `isolate` catches doesn't stop the library or reach the host's hook.
- Inside a plugin's call built with `--fuel`, running out of fuel isn't caught by an `isolate` in the call, only by the call itself ([fuel](plugin.md#fuel)).

### Cost

A call costs a `setjmp` and a few stores, tens of nanoseconds, so it suits a packet, a job or a command, not each element of a big loop.

### In C

The compiler writes each instance of `isolate`, `isolate_owned` and `isolate_unsafe` itself. What it's given goes into a struct on the stack, and a function of its own calls the closure or the function and keeps what it gives back there. The runtime's `cx_isolate` runs that function after a `setjmp`, with the thread's runtime state saved: what it's printing into, its `parallel for` bookkeeping, and how many of the runtime's locks it holds. A panic inside writes its text into a buffer instead of standard error, puts the state back and `longjmp`s to it, and the instance builds the `Panic` from the buffer. A stack that overflowed comes back from its signal handler, whose signal is unblocked then, and on Windows the page that catches the next overflow is put back with `_resetstkoflw`. Whether the overflow was in Calx code is read from the line tables a panic's trace reads, at the faulting instruction. In a debug build the runtime's small checks, such as an index's, are functions of their own with no lines, so there it's read at the call. The static library's catch around each `@export_c` call is the same machinery ([embedding](../reference/embedding.md#panics)).

## In other languages

| | Calx |
| --- | --- |
| Python's `sys.excepthook`, `threading.excepthook` | `on_panic`, for every thread, on a thread of its own |
| Python's `faulthandler.enable()` | `on_panic` takes SIGSEGV, SIGBUS, SIGILL, SIGFPE and SIGABRT too |
| Python's `faulthandler.dump_traceback(all_threads=True)` | `look` from [`std.stacks`](stacks.md), for a program that's stuck rather than one that crashed |
| Rust's `std::panic::set_hook` | `on_panic`, but the hook runs on its own thread, and the program ends after it, since Calx doesn't unwind |
| Java's `Thread.setDefaultUncaughtExceptionHandler` | `on_panic`, but the thread that panicked never goes on |
| Python's `contextvars`, or a log's `MDC` read in a handler | `push_context` and `pop_context`, which a panic prints and the hook is given |
| Python's `try: ... except Exception:` around a parser | `isolate` or `isolate_owned`, only around code that can't change anything outside it |
| Rust's `std::panic::catch_unwind` | `isolate`, which needs no `UnwindSafe`: the checker sees that nothing outside can be half changed, and what was made inside is left allocated, since nothing unwinds |
