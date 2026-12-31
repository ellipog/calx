---
title: A library for C and .NET
description: "A Calx library that other programs call: numbers for handles, statuses, structs that can grow, callbacks and when they stop, and hosts in C and C#."
---

# A library for C and .NET

`calx build --cdylib` makes a shared library that a program in any language can call, and its C header ([C libraries](../reference/embedding.md)). This page is about what to put in it, so that a host which gets something wrong is told so, rather than crash. It builds a counter with those rules, then shows them in two larger libraries in the repository, each with a host in C and one in C#:

- [`examples/replay`](../../examples/replay) keeps the last minutes of video and audio packets, and is called from the host's threads, with a packet or with many to a call.
- [`examples/native`](../../examples/native) works on a thread of its own, and calls the host back.

## The library

```calx
// kind: cdylib
import std.memory.{Global}

const FIRST_SIZE: u32 = 16

/// How a counter starts. New fields go at the end, and `struct_size` says which ones the host has.
@repr(c, "counter_config")
struct Config {
    /// `sizeof(counter_config)`.
    struct_size: u32
    /// 0.
    reserved: u32
    first: i64
}

struct Place {
    generation: u32 = 1
    value: i64? = none
}

struct Counters {
    places: List<Place>
}

/// Starts the library. One thread calls it, right after `calx_init` and before anything else is called.
@export_c(on_panic: 9)
fn counter_start() -> i32 {
    unsafe {
        let all = Global<Counters>.take() ?? Counters { places: [] }
        Global.put(all)
    }
    return 0
}

/// Makes a counter, and writes its number to `counter`.
@export_c(on_panic: 9)
fn counter_new(config: *const Config, counter: *u64) -> i32 {
    unsafe {
        if config.is_null() or counter.is_null() {
            return 1
        }
        let size = config.cast<u32>().read()
        if size < FIRST_SIZE {
            return 2
        }
        // What the host's struct has goes over zeros, and what only one of the two has is left out.
        var c = Config { struct_size: 0, reserved: 0, first: 0 }
        let to = addr_of(mut c)
        let known = to.add(1).addr() - to.addr()
        to.cast<u8>().copy_from(config.cast<u8>(), known.min(usize(size)))
        if c.reserved != 0 {
            return 1
        }

        var all = Global<Counters>.take() else return 3
        let i = all.places.position(|p| p.value == none) ?? all.places.len()
        if i == all.places.len() {
            all.places.push(Place {})
        }
        all.places[i].value = some(c.first)
        counter.write(u64(all.places[i].generation) << 32 | u64(i))
        Global.put(all)
    }
    return 0
}

/// Adds `n` to a counter, and writes what it comes to, to `now`.
@export_c(on_panic: 9)
fn counter_add(counter: u64, n: i64, now: *i64) -> i32 {
    unsafe {
        if now.is_null() {
            return 1
        }
        var all = Global<Counters>.take() else return 3
        var status = 3
        let i = usize(u32.wrap(counter))
        if i < all.places.len() and u64(all.places[i].generation) == counter >> 32 {
            if let value = all.places[i].value {
                all.places[i].value = some(value + n)
                now.write(value + n)
                status = 0
            }
        }
        Global.put(all)
        return status
    }
}

/// Gives a counter back. Its number means nothing from then on, not even once its place is used again.
@export_c(on_panic: 9)
fn counter_free(counter: u64) -> i32 {
    unsafe {
        var all = Global<Counters>.take() else return 3
        var status = 3
        let i = usize(u32.wrap(counter))
        if i < all.places.len() and u64(all.places[i].generation) == counter >> 32 and all.places[i].value != none {
            all.places[i].value = none
            all.places[i].generation += 1
            status = 0
        }
        Global.put(all)
        return status
    }
}
```

What it does on purpose:

- **Numbers, not pointers.** A handle is a place and how many times that place has been given out. A made-up number, or one given back already, is an answer, 3, and never memory that's someone else's now. So is any call before `counter_start`. .NET's `SafeHandle` holds a number as well as it does a pointer.
- **A status for every call**, with 0 for success, and what the call makes written through a pointer. `on_panic` gives the status a call returns when the library has panicked, since the 0 it would be otherwise reads as success ([panics](../reference/embedding.md#panics)).
- **Every pointer looked at before it's read**, and nothing kept: the library copies what it needs before it returns, so a host only has to keep its memory still for the length of the call.
- **`@repr(c)`** keeps a struct's fields in the order they're written, and declares it in the header with checks of its size and of each field's place, so a header that doesn't fit stops the host's compile ([structs](../reference/embedding.md#structs)). Fields that would leave a hole have a `reserved` one in it instead, which is 0. Anything else there is refused, or the field could never be given a meaning later.
- **Structs that can grow.** The host writes `sizeof` of the struct it was built with. The library reads that first, then only that many bytes, and never more than it knows. A field that an older host doesn't have is 0, so 0 has to mean what the library did before there was such a field. Reading the whole struct at once would take a later field from whatever the older host has behind its own.
- **`Global`** holds the state between calls, and is a lock: one thread at a time has the value, and the others wait. Whoever takes it puts it back on every path.
- **One start.** `Global`'s `take` only waits for a value that somebody has. Before the first `put` it gives `none` to every thread at once, so if `counter_new` made the table when it found none, two first calls would each make one, and the counters in one of them would be lost. `counter_start` puts it in while there's one thread, and everything else refuses to go on without it.

And one thing it doesn't show: a call costs little, but not nothing, so where there are many small things to pass, take an array of them and a count, and say what one that's wrong does to the others. There are two good answers:

- `jobs_give` in `examples/native` looks at all of them before it takes the first, so a bad one leaves nothing half done.
- `replay_push_all` in `examples/replay` does what a call for each would, and writes a status for each. Its packets come from a stream that goes on, so one that's refused mustn't take the good ones after it along.

What a pointer points to needs a length beside it, also when the thing says itself how long it is. `replay_push` is given how many bytes came as well as the packet that says how many there should be, so a packet that was cut short on its way is refused. Without it the library would read on into whatever comes after.

## Calling the host back

A library with a thread of its own tells the host about things by calling a function the host gave it, with a pointer of the host's that it hands back each time. Where such code goes wrong is at the end: the host stops listening, frees what its callback uses, and one more call comes. So `examples/native` promises:

- Once `jobs_unwatch` has returned 0, the callback isn't running and isn't called again. It waits for a call that's running.
- After any other status, the callback may still be running or be called again, so the host mustn't free what it uses. That's so when the library has panicked, and for a second `jobs_end` while the first is at work.
- A callback may call the library. What would have to wait for that same callback to end, such as `jobs_unwatch` or `jobs_end`, gives a status that says so, at once.
- Every job is told of exactly once, as done or as cancelled, also when the library ends with work left.

It keeps the callback in a `Global` of its own, which its thread has out for as long as the call takes. Another thread's `take` waits for the call to end, and the callback's own `take` finds nothing, which is how the library knows it's being called from inside. While the callback runs, its thread holds nothing else, so the callback can give it more work.

`Global` doesn't say who's next, so a thread that puts a value back and takes it again at once can keep the others waiting for a long time. So whoever wants the callback's `Global` counts itself first. Before each job, the library's thread waits once for as many calls as there are by then, which is a wait that ends also when new ones keep coming.

What the library can't see is the host's own locks. If the callback takes a lock, and the host holds it while it calls `jobs_unwatch`, `jobs_watch` or `jobs_end`, each waits for the other for good.

If it's the program that calls, from a thread that can't be late, such as a sound device's, see [A callback that can't wait](callbacks.md).

## A host in C

```c
#include <stdio.h>
#include "counter.h"

int main(void) {
    counter_config config = {sizeof(counter_config), 0, 40};
    uint64_t counter;
    int64_t now;
    calx_init();
    if (counter_start() != 0) return 1;
    if (counter_new(&config, &counter) != 0) return 1;
    counter_add(counter, 2, &now);
    printf("%lld\n", (long long)now);          /* 42 */
    counter_free(counter);
    printf("%d\n", counter_add(counter, 1, &now)); /* 3: it was given back */
    return calx_shutdown();
}
```

```sh
# Windows
calx build --cdylib --release counter.calx -o counter.dll
clang host.c counter.lib -o host.exe

# Linux
calx build --cdylib --release counter.calx -o libcounter.so
cc host.c -L. -lcounter -Wl,-rpath,'$ORIGIN' -o host

# macOS
calx build --cdylib --release counter.calx -o libcounter.dylib
cc host.c -L. -lcounter -Wl,-rpath,@loader_path -o host
```

Everything the host calls comes between `calx_init` and `calx_shutdown`. A call outside them ends the process, as nothing is there to answer it.

## A host in .NET

The same file, with no wrapper built in between. `LibraryImport` needs `<AllowUnsafeBlocks>true</AllowUnsafeBlocks>` in the project:

```csharp
using System.Runtime.InteropServices;

[StructLayout(LayoutKind.Sequential)]
internal struct CounterConfig
{
    public uint StructSize;
    public uint Reserved;
    public long First;
}

internal static partial class Native
{
    [LibraryImport("counter")] internal static partial void calx_init();
    [LibraryImport("counter")] internal static partial int calx_shutdown();
    [LibraryImport("counter")] internal static partial int counter_start();
    [LibraryImport("counter")] internal static partial int counter_new(in CounterConfig config, out CounterHandle counter);
    [LibraryImport("counter")] internal static partial int counter_add(CounterHandle counter, long n, out long now);
    [LibraryImport("counter")] internal static partial int counter_free(ulong counter);
}

internal sealed class CounterHandle : SafeHandle
{
    public CounterHandle() : base(0, ownsHandle: true) { }
    public override bool IsInvalid => handle == 0;
    protected override bool ReleaseHandle() => Native.counter_free((ulong)handle) == 0;
}
```

- **Structs** are `[StructLayout(LayoutKind.Sequential)]`, with the header's fields in the header's order. A `bool` in one is a `byte`.
- **Where the library is** should be the program's to say: `NativeLibrary.SetDllImportResolver`, with a full path.
- **Handles** go in a `SafeHandle`, whose `ReleaseHandle` gives the number back once, whichever of `Dispose` and the garbage collector comes first. Declare the calls with the handle's type, as `counter_add` is: then a counter that another thread disposes of is given back once the call is over. `Dispose` itself doesn't wait for that. With a plain `ulong` the counter could be given back in the middle of one. A `SafeHandle` is as large as a pointer, so a 64-bit number only fits in a 64-bit process.
- **Callbacks** are best a static method marked `[UnmanagedCallersOnly]`, whose address nothing moves or collects. A delegate works too, if the program keeps it in a field for as long as the library may call it: the library knows only its address, and the collector doesn't know the library does.
- **Exceptions** mustn't leave a callback. Catch them inside it.
- **At the end**, stop the library's own work (`jobs_end`), wait for the threads that call the library, dispose of every handle, and then call `calx_shutdown`. A handle that was forgotten is given back by the garbage collector, at any time. If that's after `calx_shutdown`, it ends the process, like any other call that late. A program that can't be sure of its handles is better off without `calx_shutdown`.

[`examples/replay`'s `Host.cs`](../../examples/replay/hosts/dotnet/Host.cs) has a handle that one thread gives back while others use it, and [`examples/native`'s](../../examples/native/hosts/dotnet/Host.cs) is called back, with collections forced while callbacks run. A program published with `PublishAot` can use the same declarations.

## What to test

- Every call with a null pointer, a made-up number, a number given back, a struct of the wrong size, and fewer bytes than something says it has. Put what's short at the end of a page with nothing after it, and reading too far crashes the test rather than pass.
- A host built before a field was added with the library that has it, and one built after with the library that doesn't.
- The end with work left, from another thread, and from inside a callback.
- The host built as C and as C++ with warnings as errors, since the header is part of what's shipped.
- Whether the library frees what it allocates. A debug build counts, and `calx_shutdown` gives 102 if anything is left. In any build, a few thousand calls should need no more memory than a hundred.
- The same work given to a plain version of the library that's easy to see is right, and the answers compared. `examples/replay` has one, a generator of made-up traffic, and a check of each answer that knows neither version.

`tests/library/replay_window.calx` and `tests/library/native_jobs.calx` are those tests for the two examples, and `tests/library/native_guide.calx`, `native_hosts_page.calx` and `native_hosts_page_dotnet.calx` are for the counter on this page.
