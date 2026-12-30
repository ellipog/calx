---
title: std.buffers
description: A pool of aligned buffers that go to other threads and to devices, and come back when the last of them is done.
---

# `std.buffers`

A pool of buffers of one size that go to other threads, to the system and to a device, and come back when the last of them is done.

A device or a codec works on a buffer after the call that gave it the buffer has returned. So giving a buffer to it isn't the end of the buffer's use, and neither is the program being done with it. The pool keeps who still has each one.

```calx
import std.buffers.{BufferPool}

fn main() {
    var pool = BufferPool.new(2, 4096, align: 4096)
    let device = pool.link()    // for the thread that hears from the device

    let id = pool.take()!
    pool.write(id, 0, [1, 2, 3])!
    let number = pool.submit(id)!    // the device has it from here on
    pool.release(id)!                // the program is done with it, and the device isn't
    println("{pool.free_count()} free")    // out: 1 free

    device.signal(number)!           // what the device's fence says
    println("{pool.free_count()} free")    // out: 2 free

    println("{match pool.write(id, 0, [9]) { ok => String("written"), err(e) => "{e}" }}")    // out: the buffer was released since
    let report = unsafe { pool.close() }
    println("{report.leaks.len()} left")    // out: 0 left
}
```

`BufferPool.new(count, size, align)` makes all the memory at once. Every buffer starts at a multiple of `align`, a power of two, and of 64, which is what `align` is when it's left out. The memory starts as zeros, and a buffer that's taken again holds what it held.

## Who has a buffer

| State | Who has it | What the owner may do | What ends it |
| --- | --- | --- | --- |
| `Owned` | The pool's owner | Anything | |
| `Mapped` | The owner, who writes in it | `map` again, `unmap`, `read` | `unmap` of every mapping, the last one first |
| `Borrowed` | Other threads, which read it | `read`, `release` | The end of each `Borrowed` |
| `Submitted` | A device | `release` | `signal` with its number or a later one, or `lose` |
| `Retired` | Whoever had it when it was released | Nothing | The last of them being done. Then it's free |

A call that doesn't fit the state gives a `BufferError` that says so, changes nothing, and is counted. A `BufferId` names one taking of a buffer. After `release`, a buffer still in use is `Retired`. Its state can still be read, but it can't be borrowed, written or released again. Once the owner reclaims the slot, its generation changes and the old id is `Stale`, even if the same memory has been taken again.

## The pool

One thread has the pool.

| Item | Does |
| --- | --- |
| `p.take() -> BufferId?` | Takes a buffer, or gives `none` when all are in use, which is counted. It never waits |
| `p.take_within(ns) -> BufferId?` | The same, and waits for one to be free, for `ns` nanoseconds at most. Needs `unsafe` |
| `p.release(id)` | Gives it back. It's free at once when nobody else has it, and otherwise once the last that has it is done |
| `p.write(id, at, bytes)`, `p.read(id, at, n, mut out)` | Copies bytes in, and out to the end of a list |
| `p.map(id) -> Mapping`, `p.unmap(m)` | Says that the owner writes in it through `m.ptr()`, and that it's done |
| `p.address(id) -> usize` | Where its memory starts, for a device or a C library |
| `p.submit(id) -> u64` | Says that a device has it from here on, and gives the number that says it's done. Call it before the device is given the buffer |
| `p.withdraw(id)` | Takes a `submit` back, since the device refused the buffer and nothing will ever signal it. Needs `unsafe` |
| `p.is_done(number)`, `p.wait_done(number, ns) -> bool` | Whether a number was signalled, and waits for it. Waiting needs `unsafe` |
| `p.signal(number)`, `p.lose()` | As a link's |
| `p.state(id) -> BufferState` | Who has it now |
| `p.collect() -> usize` | Frees the released buffers that nobody has any more. `take` does this when none is free |
| `p.free_count()`, `p.len()`, `p.size()` | How many are free, how many there are, and how many bytes each has |
| `p.counts() -> BufferCounts` | How many were `taken` and `freed` so far, how many `take`s found none free (`empty`), and how many calls were `refused` |
| `p.link() -> Link` | An end for another thread |
| `p.try_close_on_owner() -> PoolReport ! BufferPool` | Frees the pool on this thread if it can, otherwise gives the open pool back |
| `p.close(ns) -> PoolReport` | Ends the pool, and says which buffers are still in use. Needs `unsafe` |

`release`, `write`, `map` and the others that can be refused give a `BufferError`.

## Other threads and devices

A `Link` goes to another thread, and `share` makes one more.

| Item | Does |
| --- | --- |
| `l.borrow(id) -> Borrowed` | Lets this thread read the buffer until the `Borrowed` ends. Until then nobody changes it, and it isn't taken again, though its owner releases it or closes the pool |
| `b.read(at, n, mut out)`, `b.ptr()`, `b.size()`, `b.give_back()` | What's in it, and its end |
| `l.signal(number)` | Says that the device is done with everything submitted up to `number` |
| `l.lose()` | Says that the device is lost: it does nothing more with any buffer. From here on the pool gives none, and a buffer can only be released |

After device loss, a reader that already holds a buffer can still give it back. Its `read` now fails with `Lost` and leaves the destination unchanged. The pool refuses `address` too. End existing mappings and release the buffers as usual. A raw pointer already handed to a device or a C library cannot be revoked. Stop all use of those pointers before calling `lose`.

Only `signal` makes a submitted buffer's use end. That `submit` returned doesn't, nor does a wait that ran out, nor a release. Call it when the device's fence has reached the number, or when its callback has been called for it. A number that `submit` never gave is refused.

## Freeing memory on the owner's thread

Use `try_close_on_owner` when the last worker must never have to free the pool's backing allocation. Keep ownership on the thread that should free it. The call first checks that the pool is the only remaining end, then collects retired slots. Success means all buffers are free and the allocation has been freed on this thread. The report has no leaks.

Even an idle link prevents success. An outstanding borrow, an unreleased buffer or a device still working on a retired buffer also prevents success. The call never waits for any of them. On failure, keep the pool in the `err` arm, finish the outstanding work and try again. Dropping the returned pool instead uses the ordinary last-end rule. A failed attempt can have collected slots whose work already finished.

## How a job can end

| How | What to do | What happens |
| --- | --- | --- |
| The device is done | `release` | The buffer is free |
| It isn't done in time | `release` | The buffer stays the device's, and is free once its number comes |
| It refused the buffer | `withdraw`, `release` | The buffer is free |
| The job is cancelled before the device has it | `release` | The buffer is free |
| The device is lost | `lose`, `release` | The buffer is free |
| The program ends | Join the threads, then `close(ns)` | The pool waits up to `ns` for the last of them, and reports what's left |

`close` gives a `Leak` for each buffer that's still in use: which one, who has it, whether it was released, how many threads have it borrowed and, in a debug build, where it was taken. A pool that ends without `close` writes the same to standard error. The memory of a pool goes with its last end. When a device may still write in it then, it's kept until the program ends.

## What is done by when

| One thread | Another | By then |
| --- | --- | --- |
| Writes in a buffer, `unmap`s it, and passes its id on through a queue or a ring | `borrow` | What was written is there to read |
| Reads a buffer, and its `Borrowed` ends | The `take` that gives the same memory again | It has read all it will |
| Advances the completed number with `signal(number)` | Observes that number or a later one with `is_done` or `wait_done`, or reuses the slot on that basis | All the first did before advancing it is done |

`borrow`, `map`, `submit` and `release` take effect at one change of the buffer's word, which holds its generation, its state and how many read it. So of two that don't go together, one is refused. A successful `take` marks the slot in use with a release store. The last `unmap` clears the mapped bit and the end of a borrow subtracts one reader. Only the owner reclaims a retired slot, after it observes that no reader or device still has it. The allocation that holds all the slots can outlive the pool. The last pool, link or borrow to go frees it on its own thread, unless a device may still use it.

`signal` advances the completed number with an atomic compare and exchange. If the number is already high enough, the call takes effect when it sees that value. A repeated or lower signal doesn't publish any more work through the number. A device that completes jobs out of order must only signal a number once every job through that number has finished.

These rest on [atomics](../reference/unsafe.md#pointers) in the pool's memory. A look at what another thread may have changed, which is a buffer's word, the number signalled, or whether the device is lost or the pool closed, is a load with acquire, and each change of one of them releases. Between what it changes and what it looks at, `signal` has a sequentially consistent fence, and so has a wait, so a wait never misses the number that ends it. The rest is relaxed: the counts, what only the thread that reads it changes, a number that a buffer's word says is there, and the first look `signal` takes at the number it's about to raise.

## Limits

- Up to 4,095 threads at once can have one buffer borrowed, and up to four mappings for each buffer can be open.
- Inside a `parallel for`, what changes a pool, reads a buffer or asks who has one panics, since the answer would depend on timing. `b.ptr()` can be read there.
- WebAssembly modules have no threads, so `std.buffers` isn't there.

`std.buffers` is written in Calx: [std/buffers.calx](../../std/buffers.calx).
