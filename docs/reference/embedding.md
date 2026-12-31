---
title: C libraries and plugins
description: Building Calx into a C, C++, Rust or Swift program with calx build --staticlib, --cdylib and --plugin - the functions it exports with @export_c, generated headers, calx_init and calx_shutdown, @on_load functions, panics, plugin descriptors and --safe-only.
---

# C libraries and plugins

`calx build --staticlib` builds Calx code into a static library, a `.lib` on Windows and a `.a` elsewhere, which a program in another language links into itself, as it would one written in C (CLX-334). `calx build --cdylib` builds the same C-ABI library as a shared library, a `.so` on Linux, `.dll` and `.lib` import library on Windows, or `.dylib` on macOS (CLX-390). `calx build --plugin` builds a standalone C-ABI plugin on top of `--cdylib`, enforcing `--safe-only` by default and exporting a `calx_plugin_info` descriptor (CLX-620). Each carries the Calx runtime with it, exports the functions marked [`@export_c`](unsafe.md#calling-calx-from-c) with C types, and writes a C header beside it.

```sh
calx build --staticlib core.calx                 # core.lib and core.h, or libcore.a and core.h
calx build --staticlib --release core.calx -o out/libcore.a
calx check --staticlib core.calx
calx build --cdylib core.calx                    # core.dll + core.lib, libcore.so, or libcore.dylib, plus core.h
calx build --plugin myplugin.calx                # myplugin.dll/.so/.dylib and myplugin.h (--safe-only by default, always with --fuel)
calx build --plugin --allow-unsafe myplugin.calx # permits unsafe/extern and stamps trusted_required = true
```

A static library is a main file and the modules it imports, as a program is, without a `main`. It exports at least one function with `@export_c`, or has one that runs [as it's loaded](#starting-as-the-library-loads). The functions can be in any of its modules, and importing one for those alone is enough: `import audio`, and nothing of `audio` named. Unlike a [library](libraries.md) a Calx program opens, it shares nothing with another Calx program: each has a runtime of its own, and a process should link one.

## The C it exports

A host passes what C can't, such as text, JSON or a list, as a pointer and a length, and gets events back through a function it gives, with a pointer of its own that it gets back each time. This core takes its configuration as JSON, and tells the host what happens:

```calx
// kind: staticlib
import std.json
import std.json.{Json}

/// Where the core tells the host what happened: the host's function, and the context it gave.
struct Sink {
    on_event: extern "C" fn(*u8, *const u8, usize)
    ctx: *u8
}

impl Sink {
    fn tell(self, message: String) {
        unsafe { (self.on_event)(self.ctx, message.as_ptr(), message.len()) }
    }
}

struct Core {
    sink: Sink
    name: String
}

/// The `len` bytes at `p`, as text, or none if they aren't UTF-8.
unsafe fn text_at(p: *const u8, len: usize) -> String? {
    var bytes = List<u8>()
    for i in 0..len {
        bytes.push(unsafe { p.add(i).read() })
    }
    return String.from_utf8(bytes)
}

/// Starts the core with its configuration, JSON in the `len` bytes at `config`, and tells
/// `on_event`, with `ctx`, what happens. Gives back the core, which the other calls take.
@export_c
fn core_start(config: *const u8, len: usize, on_event: extern "C" fn(*u8, *const u8, usize), ctx: *u8) -> *u8 {
    let sink = unsafe { Sink { on_event: on_event, ctx: ctx } }
    var name = String("core")
    if let given = unsafe { text_at(config, len) } {
        if let ok(Json.Object(o)) = json.parse(given) {
            if let Json.Str(s) = o.find("name") {
                name = s.copy()
            }
        }
    }
    sink.tell("started {name}")
    unsafe {
        return Box(Core { sink: sink, name: name }).into_ptr().cast<u8>()
    }
}

/// Stops the core and frees it.
@export_c
fn core_stop(core: *u8) {
    let c = unsafe { core.cast<Core>().to_box() }
    c.value.sink.tell("{c.value.name} stopped")
}
```

What a library keeps between calls lives in a [box](boxes.md) C holds: `Box(x).into_ptr()` gives it to C, and `p.to_box()` takes it back, to use and free, or to give back again with `into_ptr`. When C calls with nothing of the library's, it lives in a `Global` instead ([state between calls](#state-between-calls)). The test suite's [`tests/library/staticlib.calx`](../../tests/library/staticlib.calx) is a fuller one, with a thread of the library's that runs a std.net event loop and calls the host back from there, and a message queue to it.

## The header

`calx build --staticlib core.calx` writes `core.h` beside `core.lib`, named for the library, without a `.a`'s `lib`:

```c
/* core.h: the C functions of the Calx static library core, which `calx build --staticlib` made.
 * ...how to call and link it... */
#ifndef CALX_CORE_H
#define CALX_CORE_H

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

/* Starts the library's runtime. Calling it again while it runs does nothing; after calx_shutdown(),
 * it starts it again. */
void calx_init(void);

/* Ends it: what the library printed is written out, and ... It returns 101 if a panic had stopped
 * the library ... and it returns 0. */
int calx_shutdown(void);

/* A panic in the library: what went wrong, where, the Calx calls that led there, ... */
typedef struct calx_panic {
    const char* message;  /* "index 3 is out of bounds for length 2" */
    const char* location; /* "core.calx:42:13", or the part of the runtime, such as "std.thread" */
    const char* trace;
    const char* function;
    const char* context;  /* std.panic's push_context, "while: entity 7 12\n" */
} calx_panic;

/* Has `hook` called with `ctx` for each panic in the library from now on, ... */
void calx_on_panic(void (*hook)(void* ctx, const calx_panic* panic), void* ctx);

/* The panic that stopped the library, or NULL if none has: valid until the next calx_init(). */
const calx_panic* calx_panicked(void);

/// Starts the core with its configuration, JSON in the `len` bytes at `config`, and tells
/// `on_event`, with `ctx`, what happens. Gives back the core, which the other calls take.
uint8_t* core_start(const uint8_t* config, size_t len, void (*on_event)(uint8_t*, const uint8_t*, size_t), uint8_t* ctx);

/// Stops the core and frees it.
void core_stop(uint8_t* core);

#ifdef __cplusplus
}
#endif

#endif
```

Each function's `///` comment is copied into it. Calx's types are C's: `i32` is `int32_t`, `usize` is `size_t`, `bool` is `bool`, `*T` is `T*`, `*const T` is `const T*`, and an `extern "C" fn` is a function pointer.

Text crosses as a pointer and a length. `String.from_utf8` gives `none` for bytes that aren't UTF-8, so the function can say so to C, as `text_at` above does. A host whose text is UTF-16 has [`std.text.utf16`](../std/text-utf16.md).

### Structs

A pointer to an [`@repr(c)` struct](unsafe.md#structs-c-reads) in an exported function puts the struct in the header, with those it holds or points at:

```calx
// kind: staticlib
/// How the core is set up.
@repr(c, "core_config")
struct Config {
    /// The size of this struct where the host was compiled.
    size: u32
    /// Threads to start, or 0 for as many as there are processors.
    threads: u32
}

/// Starts the core. Gives 0, or -1 if `config` isn't one this library knows.
@export_c
fn core_configure(config: *const Config) -> i32 {
    let c = unsafe { config.read() }
    return if c.size == 8 and c.threads <= 64 { 0 } else { -1 }
}
```

```c
typedef struct core_config core_config;

/// How the core is set up.
struct core_config {
    /// The size of this struct where the host was compiled.
    uint32_t size;
    /// Threads to start, or 0 for as many as there are processors.
    uint32_t threads;
};
CALX_CORE_H_LAYOUT(sizeof(core_config) == 8, "core_config has another size here");
CALX_CORE_H_ALIGN(core_config, 4, "core_config has another alignment here");
CALX_CORE_H_LAYOUT(offsetof(core_config, size) == 0, "core_config.size is elsewhere here");
CALX_CORE_H_LAYOUT(offsetof(core_config, threads) == 4, "core_config.threads is elsewhere here");
```

A [union](unsafe.md#unions) is a `union` there. The last lines check the size, alignment and field offsets at compile time. A `#pragma pack` around the header can change the alignment even when the size and offsets stay the same. A field or a parameter named with a word of C's or C++'s, such as `class`, or with the name of a type or a constant in the header, has a `_` after it. A function named with a word of C++'s is there for C only. A program that opens the library while it runs may have been compiled with an older or a newer header, which no compiler can see: a first field with the struct's size, as here, is how the library can tell.

### Enums

`@repr(c)` on an enum with a [representation](enums.md#representations) puts its numbers in the header: a type as wide as the enum is, which C's own `enum` doesn't promise, and a constant for each variant, named for the enum and the variant:

```calx
// kind: staticlib
/// What the core does between two requests.
@repr(c, "core_mode")
enum Mode: u32 {
    Off
    LowPower
    /// Only for tests.
    Manual = 100
}

/// Sets what the core does. Gives 0, or -1 for a number that isn't a `core_mode`.
@export_c
fn core_set_mode(mode: u32) -> i32 {
    let m = Mode.try_from(mode) else {
        return -1
    }
    return if m == Mode.Manual { 1 } else { 0 }
}
```

```c
/// What the core does between two requests.
typedef uint32_t core_mode;
#define CORE_MODE_OFF 0u
#define CORE_MODE_LOW_POWER 1u
/// Only for tests.
#define CORE_MODE_MANUAL 100u
```

- **The function takes the number**, not the enum, since C can pass one that no variant has. `try_from` gives `none` for that, so the library can refuse it.
- **The names** are in capitals, with a `_` where a word starts: `USB3Host` is `USB3_HOST`. The name in `@repr(c, "core_mode")` starts each of them, so two libraries whose enums have the same name in Calx needn't have it in C. Without one, the enum's own name does, and another library's enum of that name clashes with it. Two constants, types or functions of one name in a header are an error.
- **Any module's** `@repr(c)` enums are in the header, whether a function mentions them or not. An enum without it isn't, and neither is one of a library without an `@export_c` function.
- **A new variant** at the end changes none of the others' numbers. An older host that's given it back has no name for it, so it needs a `default`.

### Several libraries in one file

A C file can include the headers of several Calx libraries, in any order, if one version of Calx made them. `calx_panic`, and the types a plugin's host uses, come from the first. If the versions' types differ, the second header is an error that says so, since each library fills in its own.

Each library also has a `calx_init`, `calx_shutdown`, `calx_on_panic` and `calx_panicked` of its own, for a runtime of its own, and a program can't be linked with two functions of one name. So a program that uses two libraries builds them with `--cdylib` and opens at least one of them as it runs, with `dlopen` or `LoadLibrary`, and finds its functions with `dlsym` or `GetProcAddress`. The test suite's [`tests/library/headers_together.calx`](../../tests/library/headers_together.calx) does so with two.

## Starting and stopping

The host calls `calx_init` before anything else in the library, and `calx_shutdown` last, unless the library [starts itself as it's loaded](#starting-as-the-library-loads):

- `calx_init` does what a program's start does for the whole process, without its command line, which is the host's: std.env's `args` is empty. Calling it again while the runtime runs does nothing, and calling it after `calx_shutdown` starts the library again.
- `calx_shutdown` writes out what the library printed and puts the terminal back as it was. The library's threads must have stopped first, as a stop function of its own would see to. What its [`Global`s](#state-between-calls) hold is dropped. The threads its `parallel for` loops ran on have ended when it returns, after any loop another thread was still running. A debug build then checks that everything Calx allocated was freed, says what wasn't, and gives 102; otherwise it gives 0. After a [panic](#panics) it gives 101.
- A call into the library before `calx_init`, or after `calx_shutdown`, is refused: the runtime says which function was called and ends the process with status 101.
- A panic in the library doesn't end the process: the call returns, and the host hears why ([panics](#panics)).

Any of the host's threads can call in, and the library's threads can call the host back, at the same time ([callbacks on C's threads](unsafe.md#callbacks-on-cs-threads)). When several of them run a [`parallel for`](parallel.md) at once, the first one's has the library's threads, and the others run theirs on their own thread, with the same result.

### Unloading

A host that opened a shared library with `LoadLibrary` or `dlopen` can close it once `calx_shutdown` has returned, and open it again. Loading it starts no thread, and neither does `calx_init`: the threads for `parallel for` start with the first loop that needs them, and start again after a `calx_shutdown` and a `calx_init`.

- **Calls end first.** The host waits for its own threads to come back from the library before it closes it. `calx_shutdown` waits for the loop that's running on the library's threads, but not for a loop on a host's own thread. A loop such a call starts after `calx_shutdown` runs on the call's own thread.
- **One at a time.** `calx_init` and `calx_shutdown` aren't called while another thread is in `calx_shutdown`.
- **Threads `Thread.spawn` started** are told by `calx_shutdown`: `stopping()` is true, a queue's `wait` gives `none`, and a wait of [std.sync](../std/sync.md)'s ends as if its time were up. It doesn't wait for them. On Windows each thread the library started keeps the DLL loaded until it ends, so closing the library while one is on its way out is safe, and the DLL goes with the last of them. On Linux and macOS nothing does that, so the library's own stop function has to `join` them before the host closes it.
- **Signals and the terminal.** What a library handles with [`std.signal`](../std/signal.md), or looks after with [`std.term`](../std/term.md), is the process's. `calx_shutdown` gives the host back what it had for each signal, unless the host has set its own since, and a signal that comes after is the host's. A thread of the library's that waits for one is told, and `wait` gives `none`. On Windows the DLL goes once the system lets its handler go, which it doesn't while another handler runs, such as one of the host's that waits for the host to finish.
- **Several libraries that handle one signal** are shut down in the opposite order they first handled it, as each gives back what it found. In another order, the last one gives back the handler of one that has stopped, which ignores the signal, and once that library is closed the signal crashes the host. If it's closed already as the last one stops, the signal gets the system's own handling.
- **A signal the host had blocked** on the thread that called the library's `handle` is no longer blocked there, also after `calx_shutdown`. A host that blocks signals, to read them with `sigwait` or a `signalfd`, blocks them again.
- **A library that used [`std.http`](../std/http.md)** stays loaded on Linux and macOS after the host closes it, since the thread that runs its requests goes on. Opening it again gives the same one, which the host starts with `calx_init`, also if it [started itself](#starting-as-the-library-loads) the first time.
- **A process the host forks** has none of the library's threads. Loops and `calx_shutdown` work there, with new threads for the loops, if none of the host's threads was in the library at the fork: one that was can have held a lock that nobody gives back in the new process. `std.http` doesn't work there if the library used it before the fork, and a debug build doesn't check there that everything was freed.
- **A library that's never shut down** stays loaded on Windows after a loop, or once it handles signals, since its threads and its handler are still there. On Linux and macOS closing it then takes the code from under them, which crashes the host.
- **Not from `DllMain`.** `calx_shutdown` waits for threads to end, which they can't do while Windows holds its loader lock. Called there as the library is unloaded, it gives up waiting after 2 seconds; as the process ends, Windows has already ended every other thread, and it doesn't wait. Called from inside a loop of the library's own, by a function a chunk calls, it doesn't end the loop's threads; calling it again afterwards does.

## Starting as the library loads

A library that has to start before its host calls it, such as one preloaded into a program with `LD_PRELOAD` or one a plugin system only loads, marks a function `@on_load` (CLX-736). The system runs it as it loads the library, after the library has started its runtime as `calx_init` does, so the host doesn't call `calx_init`:

```calx
// kind: staticlib
import std.io.{flush}

/// Runs as the library is loaded, before the host's `main`.
@on_load
fn start() {
    println("core: loaded")
    flush()
}

/// Doubles a number.
@export_c
fn core_twice(x: i32) -> i32 {
    return x * 2
}
```

```c
#include <stdio.h>
#include "core.h"

int main(void) {
    printf("%d\n", core_twice(21));   /* 42, after "core: loaded" */
    return calx_shutdown();
}
```

- **The function.** One in the library's main file, which takes nothing and returns nothing, `fn NAME()`. It can't be generic, `unsafe`, `@track_caller` or `@export_c`, or fail, though it can call any of those. It's for `--staticlib` and `--cdylib` builds and an XCFramework's libraries. A program starts in `main`, and a `--plugin` runs only when its host calls it, after `bind` and `calx_init()`, so neither has one.
- **When it runs.** As the system loads the library: before the host's `main` for a static library linked into a program, or a shared library the program links or has preloaded, and inside `dlopen` or `LoadLibrary` for one it opens, on the thread that opens it. Other libraries' constructors, and the host's own, run before or after it in the order the system gives them.
- **`calx_init` and `calx_shutdown`.** It runs once for each load. A host that calls `calx_init` too finds the library running, and the call does nothing. `calx_shutdown` stops it as it stops any other, and `calx_init` starts it again, without running the function again.
- **A panic in it** stops the library as one in an `@export_c` function does ([panics](#panics)): every call returns at once with its `on_panic` value, `calx_panicked()` gives the panic, with the function's name as its `function`, and `calx_shutdown()` gives 101, until `calx_init()` starts the library again. The host hasn't given `calx_on_panic` a hook yet, so the panic is written to standard error too.
- **What it prints** is kept until there's more, as a program's output is, so `flush()` writes it at once. The rest is written by `calx_shutdown`, or, for a host that never calls it, as the process exits or a shared library is unloaded.
- **What it can do.** The system holds a lock while it loads a library, and the function runs under it: on Windows the loader lock, as `DllMain` does, in a DLL or a static library linked into one, and on Linux and macOS `dlopen`'s. So it sets up what it must and returns. It can start threads, but mustn't wait for one, as `join` or a queue's `wait` would, since on Windows a new thread doesn't start until the load is done, and shouldn't load a library, with `Library.open` or `CLibrary.open`, or start a process. Microsoft's [DLL best practices](https://learn.microsoft.com/en-us/windows/win32/dlls/dynamic-link-library-best-practices) list the rest. std.env's `args` is empty, as it is for any C-ABI library.
- **Linking a static library whole.** The function comes into a host with the runtime, which a linker takes from a static library only for a call into it. A host that calls nothing in the library, such as a shared library built from it to preload, links all of it: with `-Wl,--whole-archive` on Linux, `-Wl,-force_load` on macOS and iOS, or `/WHOLEARCHIVE` on Windows. A `--cdylib` needs nothing.

```sh
clang -shared -fPIC preload.c -Wl,--whole-archive libcore.a -Wl,--no-whole-archive -o libpreload.so -lm -lpthread -ldl
LD_PRELOAD=$PWD/libpreload.so some-program   # "core: loaded", then the program
```

`preload.c` is any C the shared library has beside the archive. The test suite's [`tests/library/on_load.calx`](../../tests/library/on_load.calx) has a host linked with the library, one that never calls `calx_shutdown`, a panic in the function, the library linked whole and preloaded, and a `--cdylib` opened and closed.

## State between calls

A call that C makes with nothing of the library's, such as a callback a C library calls with no pointer of the caller's, finds the library's state in a [`Global`](../std/memory.md#global): one value of a type for the whole process, which each call takes and puts back. While one call has it, a call on another thread waits for it, so the state is only ever changed by one thread at a time (CLX-738).

```calx
// kind: staticlib
import std.memory.{Global}

struct Counts {
    hits: i64
}

/// Starts counting.
@export_c
fn counter_start() {
    unsafe { Global.put(Counts { hits: 0 }) }
}

/// Counts a hit, from any thread. Gives the hits so far, or -1 before `counter_start`.
@export_c(on_panic: -1)
fn counter_hit() -> i64 {
    var c = unsafe { Global<Counts>.take() } else return -1
    c.hits += 1
    let hits = c.hits
    unsafe { Global.put(c) }
    return hits
}
```

- **`calx_shutdown`** drops what the cells hold, once the library's threads have been told it's stopping, so a debug build's leak check finds nothing, and `calx_init` starts the library again with them empty.
- **After a [panic](#panics)**, what they hold is dropped as `calx_init` starts the library again. A thread waiting for the value a call that panicked had taken gets `none`.
- **A thread of the library's** that's been told it has stopped gets `none` from `take`, and its `put` drops the value, so the next run starts with the cell empty.
- **A callback that comes back in** while a call on its thread has the state gets `none` from `take` rather than wait for itself, and can say so to C.

The test suite's [`tests/library/staticlib_global.calx`](../../tests/library/staticlib_global.calx) has a C host that calls in from four threads at once, a callback that comes back in while a call has the state, and a panic while another thread waits for it.

## Panics

A panic is a bug, such as an index past the end of a list or a division by zero. In a program it ends the process, saying where. A static library is part of its host's process, so a panic in it comes back to the host instead, which can say what went wrong, log it and start the library again, as a Rust host catches a panic in a Rust library with `catch_unwind` (CLX-407).

```calx
// kind: staticlib
/// The `index`th of the core's numbers, or -1 if the library panics.
@export_c(on_panic: -1)
fn core_number(index: usize) -> i64 {
    let numbers: List<i64> = [4, 8, 15]
    return numbers[index]
}
```

- **The call returns.** A panic inside an `@export_c` function returns from it to C, with what its `on_panic:` gives, or its result type's zero, `0`, `false` or `NULL`, without one ([calling Calx from C](unsafe.md#calling-calx-from-c)). A function whose every result means something, such as a count, can say whether it worked through a pointer it's given, or the host can ask `calx_panicked()` after the call.
- **The host hears why.** `calx_on_panic(hook, ctx)` has the host's function called for each panic, on the thread that panicked, before the call returns: with `ctx`, and a `calx_panic` with the message, such as `index 5 is out of bounds for length 3`, where it happened, as `core.calx:6:12`, the Calx calls that led there, innermost first, a line each, and the `@export_c` function it was in, or `NULL` for a panic on a thread of the library's own, and its `context`: the frames [`std.panic`](../std/panic.md)'s `push_context` gave the thread, a `while:` line each, innermost first, or `""`. The `calx_panic` is only valid during the call, so the hook copies what it keeps. Without a hook, a panic is written to standard error, as a program's is. The hook is the host's from `calx_on_panic` on, before `calx_init` or after it, until it's set again, and `calx_on_panic(NULL, NULL)` takes it away.
- **The library stops.** A panic leaves things half done: what the calls that panicked owned is never freed, since Calx doesn't unwind, and a value they were changing may be partly changed. So from the first panic on, every call into the library returns at once, with its `on_panic` value, without running any Calx, and `calx_panicked()` gives that first panic, until the library starts again. `calx_shutdown()` then gives 101, and `calx_init()` starts it again, from nothing: the boxes C still holds from before, such as a core `core_start` gave, are the old library's, and aren't passed to the new one, and what its [`Global`s](#state-between-calls) held is dropped. The memory the panic left is never freed, and a debug build no longer checks for leaks.
- **The library's threads are told.** A panic on a thread the library started with `Thread.spawn` ends that thread there, and `join` on it returns. The library's other threads keep running, since nothing can stop a thread safely from outside, but a queue's `wait` gives `none` to each of them from then on, as a `Global`'s `take` does, and a wait of [std.sync](../std/sync.md)'s ends as if its time were up, so a thread that takes its work from a queue ends its loop, and std.thread's [`stopping()`](../std/thread.md) turns true, for a thread that loops on something else, such as a `Net`'s `poll`, to ask between turns. `calx_shutdown` tells them too. A thread that doesn't ask runs on, and can still call the host back. Calls that were already running on other threads when the panic happened finish as they would have.
- **`parallel for`.** A panic in an iteration of a `parallel for` comes back from the call that ran the loop, once the iterations before it have run, as in a program, and the threads that help with loops wait for the next one.
- **A stack that overflows** isn't a panic in a static library. `calx_init` leaves the handlers for such faults to the host, since the host's own, such as Rust's, are for the whole process, so the process ends as the system or the host ends it, as for C code that recursed too deep.
- **`isolate`.** A panic that [`std.panic`](../std/panic.md)'s `isolate` catches inside the library comes back to it, as in a program: the library doesn't stop, and the host's hook doesn't hear of it.

A host that starts the core again after a panic:

```c
#include <stdio.h>
#include "core.h"

static void on_panic(void* ctx, const calx_panic* p) {
    (void)ctx;
    fprintf(stderr, "the core panicked in %s: %s, at %s\n%s", p->function ? p->function : "a thread of its own",
            p->message, p->location, p->trace);
}

int main(void) {
    calx_on_panic(on_panic, NULL);
    calx_init();
    if (core_number(5) == -1 && calx_panicked()) {   /* on_panic has said why */
        printf("the core stopped, as calx_shutdown says: %d\n", calx_shutdown());   /* 101 */
        calx_init();                                 /* and it starts again */
    }
    printf("%lld\n", (long long)core_number(1));     /* 8 */
    return calx_shutdown();
}
```

In Rust, `calx_panic` is a `#[repr(C)]` struct of five `*const c_char`, and the hook an `extern "C" fn(*mut c_void, *const CalxPanic)` passed as an `Option`, so `None` is `NULL`. The test suite's [`tests/library/staticlib_panic.calx`](../../tests/library/staticlib_panic.calx) has a C host that panics in a call, on a thread of the library's and in a `parallel for`, and [`staticlib_panic_rust.calx`](../../tests/library/staticlib_panic_rust.calx) a Rust one.

## Linking

The library holds the runtime's code, not the system's, so the host links the system libraries it uses:

| Platform | The host links |
| --- | --- |
| Windows | Nothing more, unless a [package](../guide/packages.md#c-and-c-in-a-package) names libraries, which the host then links too: the library names those that Calx itself needs, such as `ws2_32.lib`, for the linker. It's built for the MSVC ABI with the DLL C runtime, `/MD`, which is what Rust's `x86_64-pc-windows-msvc` and Visual Studio's defaults use |
| Linux | `-lm -lpthread -ldl` |
| macOS | Nothing more |
| iOS | Nothing more: build it as an [XCFramework](#ios-and-swift) for Xcode |

### C and C++

```sh
clang host.c core.lib -o host.exe -fms-runtime-lib=dll -fuse-ld=link -Wl,-nodefaultlib:libcmt   # Windows, with clang
cl /MD host.c core.lib                                                                          # Windows, with Visual Studio's compiler
clang host.c libcore.a -o host -lm -lpthread -ldl                                               # Linux
clang host.c libcore.a -o host                                                                  # macOS
```

On Windows, clang names the static C runtime, `libcmt`, in every link it starts for the MSVC ABI. A host built for the DLL one, as the library is, leaves it out with `-Wl,-nodefaultlib:libcmt`, or the link mixes the two and can't find C functions such as `__imp_strcspn`. A host built with `/MT`, the static C runtime, can't link the library yet.

```c
#include <stdio.h>
#include <string.h>
#include "core.h"

static void on_event(uint8_t* ctx, const uint8_t* text, size_t len) {
    (void)ctx;
    printf("%.*s\n", (int)len, (const char*)text);
}

int main(void) {
    calx_init();
    const char* config = "{\"name\": \"loom\"}";
    uint8_t* core = core_start((const uint8_t*)config, strlen(config), on_event, NULL);
    core_stop(core);
    return calx_shutdown();
}
```

### Rust

Rust declares the functions in an `extern "C"` block, as it would a C library's, and links the library by name. With Cargo, a `build.rs` says where it is:

```rust
// build.rs
fn main() {
    println!("cargo:rustc-link-search=native=out");
    println!("cargo:rustc-link-lib=static=core");
    if cfg!(target_os = "linux") {
        println!("cargo:rustc-link-lib=dylib=m");
    }
}
```

```rust
// src/main.rs
use std::os::raw::c_void;

extern "C" {
    fn calx_init();
    fn calx_shutdown() -> i32;
    fn core_start(config: *const u8, len: usize, on_event: extern "C" fn(*mut u8, *const u8, usize), ctx: *mut u8) -> *mut u8;
    fn core_stop(core: *mut u8);
}

extern "C" fn on_event(_ctx: *mut u8, text: *const u8, len: usize) {
    let bytes = unsafe { std::slice::from_raw_parts(text, len) };
    println!("{}", String::from_utf8_lossy(bytes));
}

fn main() {
    let config = br#"{"name": "loom"}"#;
    unsafe {
        calx_init();
        let core = core_start(config.as_ptr(), config.len(), on_event, std::ptr::null_mut::<c_void>().cast());
        core_stop(core);
        std::process::exit(calx_shutdown());
    }
}
```

Without Cargo, `rustc main.rs -L native=out -l static=core` links it. The `ctx` pointer is how a callback reaches the host's state, such as an `Arc` given with `Arc::into_raw`, and Rust decides whether that state may be used on the library's threads, as it would for a C library's.

### iOS and Swift

On a Mac with Xcode, `--target aarch64-ios` builds the library for an iPhone and `--target aarch64-ios-sim` for the simulator ([targets](command.md#targets)). `--xcframework` builds both and puts them in an XCFramework, which an Xcode project links as one library, whichever it builds for (CLX-408):

```sh
calx build --xcframework core.calx                           # core.xcframework
calx build --xcframework --release core.calx -o ios/Core.xcframework
calx build --staticlib --target aarch64-ios core.calx        # libcore.a and core.h, for an iPhone alone
```

The XCFramework has a folder for each, `ios-arm64` and `ios-arm64-simulator`, with the library and the header. Beside the header is a module map, so Swift imports the library as a module named for it, `import Core` for `Core.xcframework`. Both are in a folder named for the library, under `Headers`, so two XCFrameworks in one app don't put a `module.modulemap` in the same place. It's made with `xcodebuild -create-xcframework`, and replaces the XCFramework at `-o` if there is one; anything else there is an error. `--xcframework` is for `build` and `check`, takes no `--target`, and takes `--release` and `--cpu` as `--staticlib` does.

In Xcode, add it under the target's Frameworks, Libraries, and Embedded Content, as Do Not Embed, since it's a static library, or name it in a Swift package as `.binaryTarget(name: "Core", path: "Core.xcframework")`. The app links nothing more. Swift passes a closure that captures nothing as the callback, and reaches its own state through the context pointer:

```swift
import Core
import Foundation

final class Events {
    func handle(_ text: String) { print(text) }
}

calx_init()
let events = Events()
let ctx = Unmanaged.passRetained(events).toOpaque().assumingMemoryBound(to: UInt8.self)
let config = Array(#"{"name": "loom"}"#.utf8)
let core = core_start(config, config.count, { ctx, text, len in
    let events = Unmanaged<Events>.fromOpaque(UnsafeRawPointer(ctx!)).takeUnretainedValue()
    events.handle(String(decoding: UnsafeBufferPointer(start: text, count: len), as: UTF8.self))
}, ctx)
core_stop(core)
Unmanaged<Events>.fromOpaque(UnsafeRawPointer(ctx)).release()
_ = calx_shutdown()
```

The callback comes on the library's threads, so an app hands each event to its main actor, with `Task { @MainActor in ... }` or `DispatchQueue.main.async`, before it touches the screen.

What's different on iOS:

- A build runs on iOS 18 and later, on the iPhone XS and XR and every iPhone since. A release build counts on the A12's processor, and one for the simulator on the M1's.
- An app runs alone in its sandbox, which lets it start no other program, so [std.process](../std/process.md#ios) fails with `Unsupported` there, and on the simulator too, so what works on one works on the other.
- [std.keyring](../std/keyring.md) keeps its secrets in the app's own Keychain, which needs the application identifier every app Xcode builds is given.
- std.net's event loop is a kqueue, as on macOS. [std.http](../std/http.md)'s requests go through URLSession, and a [WebSocket](../std/http-websocket.md)'s and a [TLS connection](../std/net-tls.md)'s through Network.framework, where Linux and macOS use libcurl, and the library links both frameworks by itself. The app's App Transport Security applies to the requests.
- The runtime calls none of Apple's private functions, which the App Store turns an app away for: its threads wait with `os_sync_wait_on_address`.

`calx build --target aarch64-ios-sim` builds a program too, which `xcrun simctl spawn booted ./program` runs on a simulator that's started, for trying code there without an app. A program for an iPhone needs an app around it, and its signing, to run, so for an iPhone a static library is what's built.

## Shared libraries (`cdylib`)

`calx build --cdylib` builds a C-ABI shared library (`.so` on Linux, `.dll` and `.lib` import library on Windows, `.dylib` on macOS) with its own embedded runtime and a generated C header beside it (CLX-390). A host opens it at run time with `dlopen`, `LoadLibrary` or [`std.c.CLibrary`](../std/c.md), or links against it (`-lcore` on Linux and macOS, `core.lib` on Windows).

```calx
// kind: cdylib
/// Adds two 64-bit integers.
@export_c
fn math_add(a: i64, b: i64) -> i64 {
    return a + b
}

/// Returns the `index`th element, or -1 on panic.
@export_c(on_panic: -1)
fn math_pick(index: usize) -> i64 {
    let items: List<i64> = [4, 8, 15]
    return items[index]
}
```

- Only `calx_init`, `calx_shutdown`, `calx_on_panic`, `calx_panicked` and the library's `@export_c` functions are exported; all internal runtime and Calx symbols are hidden, so two loaded `--cdylib` libraries keep isolated runtimes and do not collide.
- Startup (`calx_init`), shutdown (`calx_shutdown`) and panic catching (`calx_on_panic`, `calx_panicked`, `on_panic:`) behave identically to `--staticlib`.
- An [`@on_load`](#starting-as-the-library-loads) function runs inside `dlopen` or `LoadLibrary`, or before the host's `main` for a host linked against the library, and what the library printed and didn't flush is written as it's unloaded.
- Unlike `--lib`, a `--cdylib` carries its own runtime and links its own `@link` and `[c]` dependencies, so a host does not need to match the compiler build version that built it.

## Standalone plugins (`plugin`)

`calx build --plugin` builds on `--cdylib` to emit a standalone C-ABI plugin shared library independent of the host's Calx compiler build version (CLX-620).

```calx
// kind: plugin
import std.json
import std.json.{Json}

/// Computes a score without using `unsafe` or `extern`.
@export_c
fn plugin_score(bonus: i32) -> i32 {
    if let ok(Json.Int(base)) = json.parse("40") {
        return i32.wrap(base) + bonus
    }
    return bonus
}
```

- **`--safe-only` is on by default.** A `--plugin` build forbids `unsafe` blocks, `unsafe fn`, `unsafe impl`, `extern` declarations, raw pointer types (`*T`, `*const T`), and `extern "C" fn` / `unsafe fn` types outside `std` and explicitly blessed SDK ABI glue modules.
- **Blessing SDK ABI glue modules.** Pass `--allow-unsafe-module MOD` (repeatable; matches `MOD` and `MOD.*`) or list modules in the main package's `calx.toml` under `[package]` as `allow_unsafe_modules = ["sdk.abi"]`. Code in `std` and blessed modules can use `unsafe` and `extern` without setting `trusted_required`.
- **Source nobody has looked at.** `--safe-only` is about what the plugin's own code does, not what building it does, which can run its attributes and read files it embeds. Build uploaded source with [`--sealed`](unsafe.md#sealed-builds-sealed).
- **Always built with `--fuel`.** A plugin counts a tick at each turn of a loop and each function it enters, and checks its stack, as a program built with [`--fuel`](command.md#options) does. Bound to a host ([below](#binding-a-plugin-to-its-host)), its calls count against the host's budget. Unbound, it has no budget, so the ticks only cost time.
- **Trusted plugins (`--allow-unsafe`).** Passing `--allow-unsafe` with `--plugin` lifts the `--safe-only` restriction so the plugin's own code can use `unsafe` and `extern`. If any non-`std`, non-blessed module uses `unsafe`, `extern`, or raw pointer types, the compiler stamps `trusted_required = true` into the binary's descriptor.
- **Inspecting before initialization (`calx_plugin_info`).** Every `--plugin` binary exports `const calx_plugin_descriptor* calx_plugin_info(void)`. Hosts call it after `dlopen` / `LoadLibrary` / `CLibrary.open` and **before** `calx_init()` to verify `abi_version`, inspect `trusted_required` (refusing untrusted plugins that require trust), read `calx_version`, `name` and `version`, see that it counts ticks (`fuel`), and look up exported `@export_c` symbols. A tool that mustn't load the library reads the first four from its file instead ([below](#reading-the-descriptor-without-loading-the-plugin)). `bind`, after `symbols`, is there when `struct_size` covers it, in plugins a calx with CLX-623 built:

```c
#define CALX_PLUGIN_ABI_VERSION 1u

typedef struct calx_plugin_symbol {
    const char* name;
    void* addr;
} calx_plugin_symbol;

typedef struct calx_plugin_descriptor {
    uint32_t abi_version;
    uint32_t struct_size;
    bool trusted_required;
    bool fuel;
    uint8_t reserved[6];
    const char* calx_version;
    const char* name;
    const char* version;
    size_t symbol_count;
    const calx_plugin_symbol* symbols;
    int32_t (*bind)(const calx_host* host);
} calx_plugin_descriptor;

const calx_plugin_descriptor* calx_plugin_info(void);
```

### Reading the descriptor without loading the plugin

Calling `calx_plugin_info()` means loading the library, which runs its constructors. So a tool that must never run a library's code, such as one that checks uploaded plugins, reads the descriptor's head from the file instead (CLX-662). Every `--plugin` build puts 32 bytes directly in front of the descriptor, in the same object, so no linker, LTO or `strip` separates them. The layout doesn't depend on the object format, so a reader finds the bytes by looking for the magic, with nothing to parse. `--plugin` builds ELF, PE and Mach-O libraries; wasm32 has no `--plugin` build. std.plugin.file's [`read_head`](../std/plugin-file.md) reads them from Calx.

| Offset | Size | Field |
| --- | --- | --- |
| 0 | 16 | Magic: `89 43 41 4c 58 2d 50 4c 55 47 49 4e 0d 0a 1a 0a` (`\x89CALX-PLUGIN\r\n\x1a\n`) |
| 16 | 4 | The head's layout, `u32` little-endian: 1 |
| 20 | 4 | `abi_version`, `u32` little-endian |
| 24 | 4 | `struct_size`, `u32` little-endian, for the target the library was built for |
| 28 | 1 | `trusted_required`: 0 or 1 |
| 29 | 1 | `fuel`: 0 or 1 |
| 30 | 2 | Reserved, 0 in layout 1. A reader ignores them |

The values are the ones `calx_plugin_info()` gives, little-endian whatever the target, so a reader on one platform reads a library built for another. A reader:

- refuses a file with no magic, as a library from a calx before CLX-662 is, rather than guessing;
- refuses one with the magic more than once, since it can't tell which is the library's own;
- reads the layout first, and refuses one it doesn't know, which a later calx would give a new number;
- refuses a head cut short by the end of the file, and a flag that's neither 0 nor 1.

As with `calx_plugin_info()`, the values say how the library was built. They guard against mistakes, not against a library made to lie.

### Binding a plugin to its host

A plugin has a runtime of its own, so on its own its ticks, its stack check, its allocations and its panics are its own. A thread-local variable can't cross a shared library's boundary, and a Windows DLL can't import one from the program at all, so the host gives the plugin its runtime as a table of functions instead, through `bind`, before `calx_init()` (CLX-623). A Calx host calls std.plugin's [`bind`](../std/plugin.md#plugin-libraries), which gives its own runtime's table, so a call into the plugin inside its `Heap.run` or `Instance` call counts against the call's fuel, checks its stack, allocates in its heap, and gives its panic to the call as `Stop`, while the plugin goes on. `bind` gives 1 when it bound the plugin, 0 when the plugin is running, or -1 when it can't use the table (wrong version, too small, or `enter` or `spend` is NULL); `bind(NULL)` unbinds it.

A host in another language can give a table of its own, which the plugin's header declares:

```c
#define CALX_HOST_ABI_VERSION 1u

typedef struct calx_host_call {
    int64_t fuel;          /* the ticks the thread has left, INT64_MAX for no budget */
    int64_t fuel_given;    /* the budget they're from, or -1 for no budget (the counter never stops it) */
    uintptr_t stack_floor; /* no Calx function starts below this address, or 0 */
    uintptr_t heap_lo;     /* the host's plugin heaps are the heap_span bytes from heap_lo */
    size_t heap_span;
    size_t heap_limit;     /* the bytes the heap holds at most */
    bool heap;             /* the call is in a heap of the host's: allocate with heap_alloc */
    bool catching;         /* take_panic takes a panic */
    void (*abandon)(void); /* set by the plugin before enter; call if unwinding past the call */
} calx_host_call;

typedef struct calx_host_trace_segment {
    void* const* frames; /* raw return addresses, innermost first; valid only during take_panic_frames */
    uint32_t count;
    int32_t mode;        /* 0: all frames, 1: parallel chunk, 2: outermost parallel caller, 3: nested parallel caller */
    int32_t ending;      /* for mode 3, 1-based nested inner parallel loop count on this thread; 0 otherwise */
} calx_host_trace_segment;

typedef struct calx_host {
    uint32_t abi_version; /* CALX_HOST_ABI_VERSION */
    uint32_t struct_size; /* sizeof(calx_host) */
    void (*enter)(calx_host_call* call);
    void (*spend)(int64_t ticks);
    void* (*heap_alloc)(size_t n);
    void (*heap_free)(void* p, size_t n);
    void* (*heap_realloc)(void* p, size_t old, size_t n, size_t keep);
    bool (*take_panic)(const calx_host_panic* panic);
    void (*raise)(void);
    int64_t (*registration)(uint32_t op, uint32_t index, int64_t value);
    void (*meter)(int64_t* fuel);
    void (*scope)(const int64_t* reserved_ticks, const int64_t* budget);
    bool (*take_panic_frames)(const calx_host_panic* panic, const calx_host_trace_segment* segments,
                              uint32_t segment_count);
    const uint32_t* (*interrupt)(void);
    uint64_t* (*interrupt_position)(void);
    uint64_t* (*interrupt_timing)(void);
} calx_host;
```

- An optional `interrupt` callback supplies a flag valid until the call returns or unwinds. If omitted from `struct_size`, NULL, or returning NULL, live interrupts are disabled. A plugin built with `--plugin-interrupt` stops through the budget catch after an atomic load observes a nonzero flag.
- An optional `interrupt_position` callback supplies two writable `uint64_t` cells valid for the call. The first is zero for live mode or a one-based replay target, which replaces the live flag check. Clear the second before invoking the plugin; an interruption writes which look at the flag it was to it, counted from 1.

- Each `@export_c` call sets `abandon` and calls `enter` as it starts, and the plugin's own counter and stack floor take what it gives for the call. As it returns, it gives what it spent to `spend`. A call that runs out panics at `<budget>`, as `the code ran past its budget of N ticks`, with `fuel_given` as N, and an `isolate` in the plugin can't catch it. If the host jumps past an active call without `spend` running (such as from a signal handler or a callback that panics), it calls the call's `abandon`, innermost first, to put the plugin's thread state back.
- With `heap` set (and all three heap functions non-NULL), the plugin allocates with `heap_alloc`, and frees or grows a block between `heap_lo` and `heap_lo + heap_span` with `heap_free` and `heap_realloc`. They give NULL for a block the heap can't hold, and the plugin panics, as a full heap at `heap_limit` bytes. On reentry, leave `heap` clear to keep the suspended call's allocator, or set it to supply a new heap until the call returns or is abandoned. A host that never lends a heap can leave the three functions NULL.
- With `catching` set (and both `take_panic` and `raise` non-NULL), a panic in the call comes back to the call's start, where the plugin's state is put back, and goes to `take_panic`, a `calx_host_panic` with its message, location, trace and context, valid during the call. When `struct_size` covers `take_panic_frames` and it isn't NULL, the plugin leaves `panic->trace` empty (`""`) and passes raw return-address segments through `take_panic_frames` instead of symbolizing first, so a Calx host symbolizes only if `Panic.trace` is read. The `segments` array and each `segments[i].frames` buffer are valid only during the `take_panic_frames` call; a host that keeps them must copy them. Each segment carries `mode` (0 for all frames of a call, 1 for a `parallel for` chunk's frames down to the chunk body, 2 for the thread that started the outermost `parallel for` outside the loop, 3 for a thread that started a nested inner `parallel for` inside an enclosing chunk) and `ending` (for `mode` 3, the 1-based count of nested inner parallel loops this thread is reporting a panic in; 0 for modes 0 to 2). A non-Calx C host cannot symbolize raw segments with Calx's frame rules and should leave `take_panic_frames` NULL (or omit it from `struct_size`) so the plugin symbolizes into `panic->trace` and calls `take_panic`. When `take_panic` or `take_panic_frames` gives true, the plugin calls `raise`, which mustn't return: Calx's own jumps to the host's point with `longjmp`, past the plugin's C frame for the call, and the plugin goes on. When it gives false, or without `catching`, the call returns its `on_panic` value and the plugin stops, as an unbound one does.

The optional `registration` function serves [integer handle slots](../std/plugin.md#registration-slots) for the instance the host is calling. When `struct_size` ends before this field or the function is NULL, `set` gives false and `get` gives none.

The plugin calls `meter` and `scope` after `enter` if `struct_size` covers each field and it isn't NULL. `meter` gives the address of this thread's live tick counter. `scope` gives the addresses of the ticks set aside by tighter plugin-local calls and the current budget (`-1` for unlimited). Use these pointers only on this thread during a callback, never after `spend` or `abandon`. Both ordinary and [host callbacks](../std/plugin.md#host-callbacks) spend the live counter. The ticks set aside count toward the outer balance but aren't available to the callback.

A C host that only gives budgets fills in `enter` and `spend` and leaves the rest NULL.

## How it's built

- A static library is built from the same C as a program, with the runtime's parts the code uses, and archived with `llvm-lib` on Windows, `libtool` on macOS and for iOS, and `llvm-ar` or `ar` on Linux. An XCFramework is two such libraries, built one after the other from the same C. `--verbose` prints the commands.
- A static library's release build isn't built with link-time optimization, since the host's linker, not clang's, links it. On Linux and macOS the code is position-independent, as a Rust or Swift host's executables are.
- A `--cdylib` or `--plugin` is linked directly by Calx's linker (`-shared`) with `-fvisibility=hidden` on Unix and `__declspec(dllexport)` on Windows, with ThinLTO in release builds when lld is available, a clean `SONAME` / `@rpath` install name, and an import library `.lib` beside `.dll` on Windows.
- Each `@export_c` function is a small C function of the name it's exported as, which checks that the runtime has started and calls the Calx function through `cx_staticlib_call`. That marks the place a panic comes back to with `setjmp`, and a panic writes its message and trace for the host, rather than to standard error, then goes back there with `longjmp`, past the Calx calls in between, so no C++ or Rust frame is unwound. Each thread the library starts has such a place where it starts, and each thread that helps with `parallel for` loops one where it takes its part of a loop. Every other name in the library starts with `cx_` or `calx_`, so it doesn't meet the host's.
- A library starts itself from a constructor in the runtime, which the system runs as it loads the library: an `.init_array` entry on Linux, a `__mod_init_func` one on macOS and iOS, and on Windows one the C runtime runs as the program or DLL starts. It calls `calx_init`, then the `@on_load` function through `cx_staticlib_call`, as an `@export_c` function's call does, and has the C runtime's `atexit` write out what's left of the library's output. The constructor finds the function in a small file the compiler adds to every C-ABI library, which names none in a library without one, where the constructor does nothing. The runtime names that file, so a linker that takes the runtime from a static library takes the function too.
