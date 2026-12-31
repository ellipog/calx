---
title: std.memory
description: Reclaiming allocator memory with trim, swapping values where they are, atomic memory fences, uninit stack scratch values, and process-wide Global cells.
---

# `std.memory`

`trim` gives back the memory freed values held, [`swap` and `replace`](#swapping-values) move values between places that can't be left empty, and [`Global`](#global) keeps one value of a type for the whole process.

The memory a program's freed values held, which the allocator keeps for the next ones it makes. Getting memory from the system and touching it the first time is slow, so a freed block waits for the next block of its size ([ownership](../reference/ownership.md#in-c)). After a busy while, such as a server's players flying over new land and then leaving, that can be a lot of memory nothing uses.

```calx
import std.memory.{trim}

fn main() {
    var tables = List<List<String>>()
    for i in 0..1000 {
        var t = List<String>()
        for k in 0..20 {
            t.push("row {i} {k}")
        }
        tables.push(t)
    }
    println("{tables.len()} {tables[999][19]}")    // out: 1000 row 999 19
    tables.clear()
    trim()
    println("{tables.len()}")    // out: 0
}
```

| Item | Does |
| --- | --- |
| `trim()` | Gives the system back what it can of the memory freed values held: each 64 KiB page of small blocks whose blocks are all free, the parts of other pages, a page of the system's each, that hold only free blocks, and the big blocks kept for reuse |
| `swap(mut a, mut b)` | Swaps the values of two places where they are ([below](#swapping-values)) |
| `replace(mut place, value) -> T` | Puts `value` at `place` and gives what was there |
| `fence_acquire()` | Acquire memory fence (`unsafe`), ordering later loads after earlier atomic loads |
| `fence_release()` | Release memory fence (`unsafe`), ordering earlier stores before later atomic stores |
| `fence_seq_cst()` | Sequentially consistent memory fence (`unsafe`) |
| `uninit<T: Copy>() -> T` | Returns an uninitialized value of a `Copy` type `T` (`unsafe`), avoiding zero-fill on stack scratch buffers that are written before any element is read |

How it finds what it can give back:

- **Small blocks** are 32 KiB or less. Each is cut from a 64 KiB page that holds only blocks of its size, and a page knows how many were cut from it.
- **Free blocks** go back to a list kept for each size, a batch at a time, once a thread frees more of a size than it allocates. `trim` takes that list out under the size's lock, and counts each page's blocks in it without the lock, so other threads go on taking and freeing blocks of that size meanwhile; one trim at a time counts a size. A page whose every block is there leaves the list, and the rest go back. The page goes back to the system, then to whichever size needs a page next.
- **Pages still in use** keep only the parts their blocks are on. A page's blocks in the list are mapped, and each page of the system's in it that holds only free blocks, or none, goes back. Its blocks leave the list, and count as free once the page's last block is, when the whole page goes. Blocks as big as a system page or bigger always free the system pages inside them; smaller ones free those they fill.
- **System pages** are 4 KiB on x86 and on every Windows, 16 KiB on Apple Silicon, and 4, 16 or 64 KiB on Arm Linux, which the allocator asks the system for. With 64 KiB ones, a page goes back only whole.
- **What stays:** each busy thread keeps up to 64 KiB of free blocks of each size for itself, without a lock, so those stay, and so do the system pages of pages with a block in use on them.
- **The calling thread** shares its own free blocks first.
- **Big blocks**, over 32 KiB, kept for the next block of their size go back too, up to 256 MiB globally plus a small per-thread cache (up to 4 blocks / 2 MiB per thread) that avoids global lock contention on worker threads (CLX-712). A big block that grows takes a kept one if there's one big enough, and leaves its own kept in its place, so growing doesn't add to them ([ownership](../reference/ownership.md#in-c)).

The allocator also trims on its own. After every 64 MiB of new pages, a thread that takes a page trims the size whose list holds the most, if that's 16 MiB or more. So memory one size freed goes to the others while the program is busy. It does it in steps of a few milliseconds, the next after each 512 KiB of new pages, so no thread stops for the whole of it. `trim()` is for when it's quiet, and nothing takes new pages to set that off.

A thread that has waited on an empty [queue](thread.md#queues) for 2 seconds is idle, as a pool's worker is between bursts. It stops cutting from its pages, shares the free blocks it kept, as it would if it ended, and trims, though only whole pages, since other threads may still be busy and want those blocks. That goes in steps too, and the thread looks at its queue between them, so a message sent meanwhile waits a few milliseconds at most; what's left goes the next time a thread is idle. So the memory idle threads hold goes back without the program asking, and `trim()` from any one thread can give back the pages their blocks held up. Its wait goes on as before. A server whose 31 generator threads went idle after a flight over new land went from 1,225 MB to 861 MB 2 seconds after, and to 428 MB once its own `trim()` ran, where it had stayed at 693 MB.

With one value in 16 of a size kept and the rest freed, so every page has some in use, `trim` takes a program from 209 MB to 52 MB with 1,000-byte strings, from 611 MB to 75 MB with 3,000-byte ones, and from 796 MB to 101 MB with 9,000-byte ones, where before it gave back nearly none; with 300 bytes or less, each 4 KiB holds one kept, and stays.

A thread that ends shares the free blocks it kept in the same way, but not once the program is exiting. By then the system may have stopped the other threads wherever they were, one of them perhaps holding a size's lock, and the memory goes back with the process anyway. On Windows, a program whose `main` returned could hang on its way out, its last thread spinning on a lock a stopped thread held. A server stopped while it was generating hung on the first of 25 tries.

On macOS a thread that ends shares them before the system frees the memory its thread-local variables were in, since the blocks it kept are listed there. Shared from a pthread key's destructor, as on Linux, they were read from that memory after macOS had freed it, and once something else had been allocated there, the next thread to take those blocks crashed: in 26 runs of 5,000 of a test that sends blocks between 4 threads while `trim` runs, and in none since.

What a busy thread keeps of each size was 256 KiB until it was cut to 64 KiB. Generating a world with 31 threads, a server's peak went from 1,204 MB to 1,132 MB, and it generated as fast; keeping less than 64 KiB saved little more.

What `trim` gives back depends on what every thread has freed, and when, so it doesn't say. A program's results never depend on it. Debug builds, and builds with AddressSanitizer, use `malloc`, and there `trim` does nothing.

## Swapping values

A value can't move out of a field of a `mut` view, since the caller still owns it, or out of a list by indexing ([ownership](../reference/ownership.md#moving-fields)). An optional can give its value up with `take`. For anything else, `swap` gives the place another value for it, and `replace` does so with one the caller moves in:

```calx
import std.memory.{replace, swap}

struct Encoder {
    input: List<u8>
    sent: usize
}

// Encodes `packet` in place, and hands the last one's list back to be filled again.
fn encode(e: mut Encoder, packet: mut List<u8>) {
    swap(mut e.input, mut packet)
    e.sent += e.input.len()
}

fn main() {
    var e = Encoder { input: [], sent: 0 }
    var packet: List<u8> = [1, 2, 3]
    encode(mut e, mut packet)
    println("{e.input} {packet.len()} {e.sent}")    // out: [1, 2, 3] 0 3
    let last = replace(mut e.input, [])
    println("{last} {e.input.len()}")    // out: [1, 2, 3] 0
}
```

Only the values' own bytes move, as in any move. What a list, a string or a box holds stays where it is, and nothing is copied deeply, dropped or allocated. The compiler knows the size of each `T`, so a small one takes a few instructions, and a big one is swapped 64 bytes at a time. Both places have to be ones that can be changed, and they can't be parts of each other: `swap(mut a, mut a)` doesn't compile, as with any two `mut` arguments. To swap two elements of one list, use its [`swap`](../reference/lists.md).

## Uninitialized scratch buffers and fences

`uninit<T: Copy>()` avoids zero-initializing large stack arrays or structs when every element is written before it is read. Reading uninitialized bytes is undefined behavior, so calling `uninit` requires `unsafe`.

```calx
import std.memory.{uninit}

fn main() {
    var buf: [i32; 4] = unsafe { uninit() }
    for i in 0usize..4usize {
        buf[i] = i32.wrap(i) * 10
    }
    println("{buf[0]} {buf[3]}")    // out: 0 30
}
```

`fence_acquire()`, `fence_release()`, and `fence_seq_cst()` emit `atomic_thread_fence` barriers for lock-free algorithms built on [raw pointer atomics](../reference/unsafe.md#pointers).

## Global

`Global<T>` keeps one value of a type for the whole process, for code that C calls without a way to pass it what it needs, such as the comparison C's `qsort` calls, or a [static library](../reference/embedding.md#state-between-calls)'s `@export_c` functions, whose C caller holds nothing of the library's (CLX-738). Each type has one cell, which holds a value of it or none. `put` moves a value in, and `take` moves it out, so the code that took it owns it, changes it as it would any value, and puts it back:

```calx
import std.memory.{Global}

extern "C" {
    fn qsort(base: *u8, n: usize, size: usize, compare: extern "C" fn(*const u8, *const u8) -> i32)
}

/// How the sort goes, which `qsort` has no way to pass its comparison.
struct Sorting {
    descending: bool
    compares: i64
}

@export_c
fn compare(a: *const u8, b: *const u8) -> i32 {
    var s = unsafe { Global<Sorting>.take() } else return 0
    s.compares += 1
    let x = unsafe { a.cast<i32>().read() }
    let y = unsafe { b.cast<i32>().read() }
    var order: i32 = 0
    if x < y {
        order = -1
    } else if x > y {
        order = 1
    }
    if s.descending {
        order = -order
    }
    unsafe { Global.put(s) }
    return order
}

fn main() {
    var numbers: List<i32> = [5, 3, 9, 1]
    unsafe {
        Global.put(Sorting { descending: true, compares: 0 })
        qsort(numbers.as_mut_ptr().cast<u8>(), numbers.len(), 4, compare)
    }
    let s = unsafe { Global<Sorting>.take() } else return
    println("{numbers}")    // out: [9, 5, 3, 1]
    println("{s.compares >= 3}")    // out: true
}
```

| Item | Does |
| --- | --- |
| `Global.put(value)` | Moves `value` into its type's cell, and wakes a thread waiting for it. A value the cell held is dropped |
| `Global<T>.take() -> T?` | Moves the value out of `T`'s cell, for the caller to put back. While another thread has it, waits for it to be put back. Gives `none` when the cell holds none, or when this thread has it |

- **Both need `unsafe`.** Which thread gets the value first, and whether another has it, depend on timing, as reading the clock does (D88).
- **One cell for each type.** `Global<Sorting>` is the same cell wherever the program names it, in any module. So a cell is for a type made for it, such as `Sorting` above, not for `i32` or `String`, which other code may keep there too.
- **It's a lock.** While a thread has the value, a `take` on another waits until it's put back, so only one thread at a time has it, and C can call from as many threads as it likes. A value never put back leaves them waiting, as a lock never given back would. So put it back on every path out, hold it no longer than the work needs, and don't wait for another thread while holding it. Code that holds two values takes them in the same order everywhere, or two threads could each wait for the other's. Before the first `put` nobody waits, and `take` gives every thread that asks `none` at once, so one thread puts the value in before the others look for it.
- **Taking it again on the same thread** gives `none` at once, rather than wait for itself. That's a callback C makes while the code that took the value is calling C: a library's function that has its state and calls C, which calls back into the library, finds the state gone there.
- **`T` is `Send`**, since the value can be taken on any thread. A struct holding a pointer C gave is, once it says so with `unsafe impl Send` ([callbacks on C's threads](../reference/unsafe.md#callbacks-on-cs-threads)).
- **Not inside a `parallel for`.** Which iteration got the value first would depend on the threads, so a `Global` used inside one panics, as a [queue](thread.md#queues) does (D21).
- **Not in a plugin's call.** The value would outlive the call's [heap](plugin.md), so a `Global` used inside `Heap.run` or an `Instance`'s call panics.
- **Dropped at the end.** What a cell holds when `main` returns is dropped, a [`@handle`](../reference/unsafe.md#owning-what-c-gave) type's `drop` with it, so a debug build's leak check finds nothing. A `drop` can use a `Global` too. `exit` and a panic end the program without dropping it, as they do the rest. Each test `calx test` runs starts with every cell empty.
- **A library has cells of its own.** A [library](../reference/libraries.md) the program opens has a cell for each of its types, apart from the program's, even with the same names. They're dropped as its last open is closed, by its own code, and opened again it starts with them empty. A static library's are dropped by `calx_shutdown`, and by `calx_init` after a panic ([state between calls](../reference/embedding.md#state-between-calls)).
- **A panic between `take` and `put`** ends the program, or stops a static library, whose cells are emptied when it starts again. Code given to [`isolate_unsafe`](panic.md#what-it-refuses), or a function given to `isolate` that uses `unsafe` inside, mustn't panic between them: the value would stay taken, and other threads would wait for it for good.
- **WebAssembly.** A `wasm32` build runs on one thread, and keeps what the cells hold when `main` returns, for the exports the host calls after.

Each function that uses a cell finds it the first time it runs. After that, `take` and `put` cost a lock, as a queue's `send` does, and a copy of the value's own bytes: a `List`'s or a `String`'s elements stay where they are.

### In C

The compiler writes each instance of `put` and `take` itself. Its cell comes from the runtime's `cx_global_cell`, by the C name of the instance's `Global<T>` and the binary, the program or a library, then stays in a `static` of the instance's. The runtime keeps the cells in `calx_thread.c`, in memory from the system's allocator, which outlives every leak check, with a lock and a condition variable each, as a queue has.
