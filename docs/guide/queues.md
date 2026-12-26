---
title: Between two threads
description: "A queue of a fixed size between a thread that can't wait and one that may be slow: what to do when it's full, and how to end both without losing anything."
---

# Between two threads

Many programs have a thread that must not be late next to one that sometimes is: sound comes in every ten milliseconds, and the disk it goes to now and then takes half a second. This page puts a queue between two such threads, one that can't grow, and goes through what has to be decided then: what happens when it's full, who hears of it, what goes in it, and how it ends.

## A queue that grows

The queues of [`std.thread`](../std/thread.md) take whatever they're given. Here three blocks come in for each one that's written:

```calx
fn main() {
    var blocks = Receiver<i32>()
    var to = blocks.sender()
    var written = 0
    for n in 1..=3000 {
        to.send(n)
        if n % 3 == 0 {
            _ = blocks.next()
            written += 1
        }
    }
    var left = 0
    while blocks.next() != none {
        left += 1
    }
    println("{written} written, {left} still in memory")    // out: 1000 written, 2000 still in memory
}
```

Nothing went wrong, and nothing said so. A program that does this for an hour runs out of memory in a place that has nothing to do with the cause. A queue with a fixed amount of room turns that into something the program sees at once.

## A ring

[`std.ring`](../std/ring.md) makes its memory when it's made, and neither end ever waits, locks or allocates after that. That's what the thread that can't be late needs:

```calx
import std.ring.{Consumer, Producer, ring}

// What the system calls every ten milliseconds.
fn on_sound(to: mut Producer<i32>, block: i32) {
    if to.push_or_drop(block) {
        to.wake()
    }
}

// What the other thread does when it gets to it.
fn write_out(from: mut Consumer<i32>) -> i32 {
    var n = 0
    while from.try_pop() != none {
        n += 1
    }
    return n
}

fn main() {
    let (producer, consumer) = ring<i32>(8)
    var to = producer
    var from = consumer
    for block in 1..=5 {
        on_sound(mut to, block)
    }
    println("{write_out(mut from)} written")    // out: 5 written

    // The disk is busy for a while.
    for block in 6..=17 {
        on_sound(mut to, block)
    }
    println("{write_out(mut from)} written, {to.counts().dropped} dropped")    // out: 8 written, 4 dropped
}
```

It has two ends, and each is a value with one owner. `on_sound` has the producer and the other thread has the consumer, so nobody can put in from two threads by mistake: the compiler refuses to give the producer away twice.

How much room? As much as comes in during the longest time the other side may be away. Ten milliseconds a block and half a second of disk is 50 blocks, so 64 leaves some to spare. Then the ring being full means that something is wrong, and the count says so.

## When it's full

Something has to go, and only the program knows what matters least. There are four answers:

- **The newest goes.** `push_or_drop`, as above. What was there stays in order, with a hole at the end. Good for sound, where the listener hears one gap.
- **The oldest goes.** The consumer drops it, with `keep_newest`, once it finds it's behind. Good for the position of a mouse, where only the last one counts.
- **The one who sends keeps it.** `try_push` gives the item back.
- **The one who sends waits.** Good between two steps that are both allowed to be late, and never for the thread that isn't.

Whichever it is, count it, and show the count somewhere. A gap that's counted is a disk that's too slow, and one that isn't is a bug report that nobody can explain.

## Between steps that may wait

After the first queue the work often goes on through more threads: one that packs, one that writes. They may wait, so they can have a queue that says what it does when it's full. That's [`std.stage`](../std/stage.md), whose policy is chosen once, where it's made:

```calx
import std.stage.{Policy, Sent, Took, stage}

fn main() {
    // Pictures of a video. Each builds on the one before, but for every fourth, which stands alone.
    let (to, from) = stage<i32>(3, Policy.KeepGroups)
    var lost = 0
    for n in 0..8 {
        match to.send(n, starts: n % 4 == 0) {
            Sent.Dropped(_) => lost += 1,
            _ => {},
        }
        // The next step takes one now and then, which makes room.
        if n == 3 or n == 5 {
            _ = unsafe { from.take() }
        }
    }
    to.close()
    println("{lost} lost")    // out: 4 lost
    loop {
        match unsafe { from.take() } {
            Took.Item(n, missed) => println("picture {n}, {missed} missed before it"),
            Took.Ended(missed) => {
                println("{missed} missed after the last")
                break
            },
            Took.TimedOut => {},
        }
    }
    // out: picture 2, 0 missed before it
    // out: picture 4, 1 missed before it
    // out: 3 missed after the last
}
```

Picture 5 found no room. By 6 there was some again, but 6 builds on 5, so it would have come out broken, and 7 too. `KeepGroups` drops until the next that stands alone, so all that comes out can be shown, and the taker is told where something is missing.

## Big things stay where they are

A picture is eight million bytes, and copying it into a queue and out again is most of the work the program does. So don't: keep the pictures in a [pool](../std/buffers.md) and send their numbers.

```calx
import std.buffers.{BufferId, BufferPool}
import std.ring.{ring}

fn main() {
    var pool = BufferPool.new(3, 1024)
    let (producer, consumer) = ring<BufferId>(3)
    var to = producer
    var from = consumer
    var no_buffer = 0
    for n in 1..=5 {
        match pool.take() {
            some(id) => {
                pool.write(id, 0, [u8.wrap(n)])!
                _ = to.try_push(id)
            },
            none => no_buffer += 1,
        }
    }
    println("{no_buffer} had no buffer")    // out: 2 had no buffer
    while let id = from.try_pop() {
        pool.release(id)!
    }
    println("{pool.free_count()} free again")    // out: 3 free again
    let report = unsafe { pool.close() }
    println("{report.leaks.len()} left behind")    // out: 0 left behind
}
```

Now the pool is what runs out, and the ring, with as much room as the pool has buffers, never does. There's one place left where something can be missing, and one count to look at. A number that's used after its buffer was given back is refused, also if the buffer has been taken again since.

Here one thread does it all. With two, the pool stays with the one that fills the buffers, and the other reads them through a [`Link`](../std/buffers.md#other-threads-and-devices) and sends each number back on a second ring, once it's done with it.

## Ending it

A program that ends while things are in its queues loses them, and one that waits for a thread that waits for it never ends. A [`Group`](../std/workers.md) has the threads, and ends them in the order the work goes through them:

```calx
import std.stage.{Input, Output, Policy, Took, stage}
import std.sync.{Stop}
import std.workers.{Ending, Group, Work}

struct Pack {
    from: Output<i32>
    to: Input<String>
}

impl Work for Pack {
    fn run(own self, stop: Stop) {
        var from = self.from
        var to = self.to
        from.stop_with(stop.share())
        to.stop_with(stop.share())
        loop {
            match unsafe { from.take() } {
                Took.Item(n, _) => {
                    _ = unsafe { to.send_within("block {n}", 1000000000) }
                },
                _ => break,
            }
        }
    }
}

struct Write {
    from: Output<String>
    done: Sender<i32>
}

impl Work for Write {
    fn run(own self, stop: Stop) {
        var from = self.from
        var done = self.done
        from.stop_with(stop.share())
        var n = 0
        loop {
            match unsafe { from.take() } {
                Took.Item(_, _) => n += 1,
                _ => break,
            }
        }
        done.send(n)
    }
}

fn main() {
    let (blocks, to_pack) = stage<i32>(4, Policy.Refuse)
    let (packed, to_write) = stage<String>(4, Policy.Refuse)
    var written = Receiver<i32>()
    var group = Group.new()
    let pack = unsafe { group.start(String("pack"), Pack { from: to_pack, to: packed }) }!
    _ = unsafe { group.start(String("write"), Write { from: to_write, done: written.sender() }, after: [pack]) }!
    for n in 1..=100 {
        _ = unsafe { blocks.send_within(n, 1000000000) }
    }
    let report = unsafe { group.finish(Ending.Drain) }
    println("{written.next() ?? 0} written, {report.panics()} panicked")    // out: 100 written, 0 panicked
}
```

`Drain` tells `pack` to finish what it has, waits until it has, and only then tells `write`. So the hundredth block is written, though the first thread was done with it long before. `Ending.DrainWithin` is for a user who has closed the window and is waiting: it does the same for as long as it's given, and says if that wasn't enough.

## Checking it

The rules of a program like this fit in a line or two, and a test can hold it to them however the threads ran: every block is written, dropped and counted, or still there. That's the test to write first, since it needs no timing at all:

```calx
import std.ring.{ring}

fn main() {
    var x: u64 = 7
    let (producer, consumer) = ring<i32>(5)
    var to = producer
    var from = consumer
    var taken: u64 = 0
    for _ in 0..10000 {
        x = x.wrapping_mul(6364136223846793005).wrapping_add(1442695040888963407)
        if (x >> 33) % 5 < 3 {
            _ = to.push_or_drop(1)
        } else if from.try_pop() != none {
            taken += 1
        }
        let c = to.counts()
        assert(c.pushed == taken + u64(from.len()))
        assert(from.len() <= 5)
    }
    let c = to.counts()
    println("{c.pushed + c.dropped >= 5000} {c.dropped > 0}")    // out: true true
}
```

What such a test can't show is what happens between two steps of the threads themselves. [Finding mistakes](finding-mistakes.md#in-every-order) tries a program's threads in every order, and [`std.model`](../std/model.md) goes through every state of a small copy of it, which is how the ring itself was checked.
