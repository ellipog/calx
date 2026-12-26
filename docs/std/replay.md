---
title: std.replay
description: A log of what a program was told by the clock, the network and the rest of the world, which runs it again the same way and says where a run first differs.
---

# `std.replay`

A program that reads the clock, the network or a file does something else each time. One that asks for those through a `Tape` can be run again as it went.

```calx
import std.replay.{Tape}

// A tick that's told the time, and works out a state from it.
fn tick(tape: mut Tape, state: u64, clock: u64) -> u64 {
    let now = tape.number("clock", || clock)
    let next = state.wrapping_mul(31).wrapping_add(now)
    tape.check("state", next)
    return next
}

fn main() {
    var tape = Tape.record()
    var state: u64 = 0
    for clock in [1000u64, 1050, 1101] {
        state = tick(mut tape, state, clock)
    }
    let log = tape.log()

    // The clock says something else now, but the tape says what it said then.
    var again = Tape.play(log)!
    var replayed: u64 = 0
    for _ in 0..3 {
        replayed = tick(mut again, replayed, 9999)
    }
    again.ended()
    println("{replayed == state}")    // out: true
}
```

What comes from outside goes through `number` or `bytes`, which call the closure and write down what it gave, or give what's in the log and don't call it. What the program works out goes through `check`: the first that differs in a replay panics there, and says which event it was, what it's named, and what both runs had. So does an event of another name or kind, since the program has gone another way by then.

| Item | Does |
| --- | --- |
| `Tape.off()` | Calls each closure and keeps nothing. This is what a program runs with when nothing's to be recorded; each call costs one branch, and what it takes to make the name if that isn't a literal |
| `Tape.record(about: [], most: 16777216, scopes: [])` | Writes down what it's given, and keeps about `most` bytes of it: the part being written comes on top, and a part longer than `most` is kept whole. `about` is for what's needed to run it again, such as a version, a seed or settings. With `scopes`, it writes down only the names whose part before the first `.` is one of them, as `["net"]` does `net.receive`, and a replay asks for the rest again. Checkpoints are always kept |
| `Tape.play(log) -> Tape ! LogError` | Plays one back |
| `number(name, ask) -> u64`, `bytes(name, ask) -> List<u8>` | Something from outside |
| `secret(name, ask) -> List<u8>` | The same for what a log mustn't hold, such as a password: it keeps only that it was asked for, and a replay asks again |
| `check(name, value)`, `check_bytes(name, value)` | Something worked out, which a replay compares |
| `checkpoint(state)` | The whole state, which a replay can start from: `starts_from()` gives it |
| `ended()` | Panics in a replay that has more to come |
| `log() -> List<u8>`, `save(path)` | The log, and writes it to a file |
| `first_difference(a, b)` | Where two logs first differ, or `none`. One that dropped its beginning is compared from its first checkpoint, and without one it's an error |
| `save_on_panic(path, tape, body)` | Runs `body` with the tape, and saves the log only if it panics. What the panic said is in the log as `about("panic")`, so it mustn't quote a secret. A tape that plays a log saves none |

`number` and `bytes` have no place for an error, so one that a replay should hear too goes into the bytes:

```calx
import std.replay.{Tape}

// What the other side answered, or why it didn't.
fn answer(tape: mut Tape, up: bool) -> String ! String {
    let told = tape.bytes("net.answer", || (if up { "+hello" } else { "-timed out" }).to_bytes())
    let text = String.from_utf8(told[1..].copy()) else fail "not text"
    if told[0] == b'-' {
        fail text
    }
    return text
}

fn shown(tape: mut Tape, up: bool) -> String {
    return match answer(mut tape, up) {
        ok(text) => text,
        err(why) => "it failed: {why}",
    }
}

fn main() {
    var tape = Tape.record()
    println(shown(mut tape, false))    // out: it failed: timed out
    var again = Tape.play(tape.log())!
    println(shown(mut again, true))    // out: it failed: timed out
}
```

The services of [`std.sim`](sim.md) don't go through a tape by themselves. A `Clock` or `Files` of your own that asks one is a few lines like these.

## What a log keeps

Nothing is written down but what's given to the tape. A log starts with its version, has a checksum for each part, and holds each number and each run of bytes as what changed since the last of the same name. A log that's cut short, damaged, or of another version isn't played: `Tape.play` gives a `LogError` that says which.

A tape that's full drops its oldest parts. A replay then starts from the first `checkpoint` that's left, and with none left, `Tape.play` says so. So `most` has to hold a checkpoint and what comes until the next. A server that makes one now and then keeps its last minutes in a set amount of memory, and `save_on_panic` writes them down only when something goes wrong.

A log doesn't record the order threads went in. A [`parallel for`](../reference/parallel.md) gives the same in any order, so it needs none; for a program's own threads, record what each receives from its queue, or find the order with [`std.schedule`](schedule.md).

[`@deterministic`](../reference/attributes.md#effects) on a function says at compile time that it asks for nothing from outside, so that all it needs is what it's given.
