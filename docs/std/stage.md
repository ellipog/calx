---
title: std.stage
description: A queue with room for a fixed number of items between two steps, with a policy for when the second falls behind.
---

# `std.stage`

A queue with room for a fixed number of items between two steps of a program, which says what's done when the second step falls behind.

Work goes through steps, such as taking a picture, encoding it and writing it to disk, each on a thread of its own. When one is slower than the one before it, something has to give, and a queue that grows only puts that off until there's no memory left.

```calx
import std.stage.{Policy, Sent, Took, stage}

fn main() {
    let (to, from) = stage<i32>(3, Policy.DropOldest)
    for n in 1..=5 {
        match to.send(n) {
            Sent.Dropped(old) => println("{old} makes room"),
            _ => {},
        }
    }
    // out: 1 makes room
    // out: 2 makes room
    to.close()
    loop {
        match unsafe { from.take() } {
            Took.Item(n, missed) => println("{n}, {missed} missed before it"),
            _ => break,
        }
    }
    // out: 3, 2 missed before it
    // out: 4, 0 missed before it
    // out: 5, 0 missed before it
}
```

`stage<T>(capacity, policy, urgent)` gives the two ends, an `Input` and an `Output`. `T` is any type that's `Send`.

## Policies

What `send` does with an item when there's no room:

| Policy | Does | Gives |
| --- | --- | --- |
| `Policy.Refuse` | Nothing. The sender may send it again | `Refused(item)` |
| `Policy.DropNewest` | Drops it | `Dropped(item)` |
| `Policy.DropOldest` | Drops the oldest item there is, and takes the new one | `Dropped(oldest)` |
| `Policy.KeepGroups` | Drops it, and everything after it up to the next item that starts a group | `Dropped(item)` |

A dropped item goes back to the sender, so what it stands for, such as a [buffer](buffers.md), can be let go of, on the thread that sent. The other end is told how many are missing, and where: each `Took.Item` comes with how many were dropped just before it, and `Took.Ended` with how many after the last.

`KeepGroups` is for items that build on the ones before them, as the pictures of a video do. An item sent with `starts: true` needs none before it. A group that loses one loses the rest too, though there's room again, so every item that comes out can be used. A group is whatever is sent between two starts, by any end, so give each sender a stage of its own when several send groups.

An item that comes back as `Refused` isn't missing as far as the stage knows, since its sender may send it again. So with `KeepGroups` a sender that waits for room with `send_within`, and gets the item back, sends the same one before the next. One that won't wait any longer gives it to `send`, which keeps it, or drops it with the rest of its group:

```calx
import std.stage.{Input, Policy, Sent, stage}

// Waits a millisecond for room, and then lets the policy decide.
fn pass_on(to: Input<str>, picture: str, starts: bool) -> str {
    let back = match unsafe { to.send_within(picture, 1000000, starts) } {
        Sent.Refused(same) => same,
        _ => return "kept, or its group was dropped",
    }
    return match to.send(back, starts) {
        Sent.Kept => "kept after all",
        _ => "dropped, with what builds on it",
    }
}

fn main() {
    let (to, from) = stage<str>(2, Policy.KeepGroups)
    println(pass_on(to, "one", true))      // out: kept, or its group was dropped
    println(pass_on(to, "two", false))     // out: kept, or its group was dropped
    println(pass_on(to, "three", false))   // out: dropped, with what builds on it
    _ = unsafe { from.take() }
    println(pass_on(to, "four", false))    // out: kept, or its group was dropped
    println(pass_on(to, "five", true))     // out: kept, or its group was dropped
    println("{unsafe { from.take() }}")    // out: Item(two, 0)
    println("{unsafe { from.take() }}")    // out: Item(five, 2)
}
```

## Sending

| Item | Does |
| --- | --- |
| `i.send(value, starts) -> Sent<T>` | Sends it, by the policy when there's no room. It never waits for room |
| `i.send_within(value, ns, starts) -> Sent<T>` | Waits for room, for `ns` nanoseconds at most, whatever the policy: the step before goes no faster than the one after. Gives `Refused` when the time is up, for the sender to send again. Needs `unsafe` |
| `i.send_urgent(value) -> Sent<T>` | Sends it into the room for urgent items, which are taken before every other, in their order. `Refused` when that's full |
| `i.stop_with(stop: own Stop)` | Has `send_within` give up when this [`Stop`](sync.md#stopping) says to end now |
| `i.share()` | Another end, for one more thread that sends |

Each gives `Closed(item)` once the taking end is gone. What was sent before and not taken is dropped as that end goes, on its thread, so a buffer goes back to its pool, and one who waits for an answer from an item's `Sender` hears that none comes. If the taking end goes inside a `parallel for`, it can't take the lock there. The last end to go drops the remaining items instead, so an item that has an `Input` of the same stage is never dropped then: let the taking end go outside the loop.

## Taking

| Item | Does |
| --- | --- |
| `o.take(ns) -> Took<T>` | Takes the oldest urgent item, or else the oldest, and waits for one, for `ns` nanoseconds at most. `Took.TimedOut` when none came, and `Took.Ended` once every sender is gone and nothing is left. Needs `unsafe` |
| `o.catch_up(mut gone) -> usize` | Drops the items before the newest that starts a group into `gone`, for a thread that has fallen behind |
| `o.stop_with(stop: own Stop)` | Has `take` give `Ended` once `stop` says to finish and nothing is left, and at once when it says to end now |
| `o.len()` | How many items there are |

`counts()` on either end gives, as `StageCounts`, how many were kept, refused, dropped and taken, how many waits for room ran out, and the most there were at once, which is never over `capacity` and `urgent` together.

## What is done by when

What a thread did before it sent an item is done by the time another takes it. What the taker did before it took an item is done by the time a `send_within` that waited for its place returns. A call takes effect at one moment while it has the stage's lock: a `send` where the item goes in or another goes out, a `take` where the item comes out. The items a `Took.Item` says are missing were all sent after the ordinary item taken before it, and before this one.

A thread that waits sleeps until something is sent or taken. It releases the lock before sleeping. A normal send or take moves one item at a time, but `catch_up` holds the lock while it scans the queue and appends the discarded items to `gone`. Reserve room in `gone` first to avoid growing it under the lock.

In a [static library or a shared one](../reference/embedding.md), a thread that waits is woken once the library has stopped: `take` gives what's left and then `Ended`, and `send_within` gives `Refused`.

A thread that a callback of the system's runs on can't use even that: give it a [ring](ring.md), and have a worker pass on what comes out of it.

WebAssembly modules have no threads, so `std.stage` isn't there.

`std.stage` is written in Calx: [std/stage.calx](../../std/stage.calx).
