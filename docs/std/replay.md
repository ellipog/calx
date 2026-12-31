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
| `Tape.off()` | Calls each closure and keeps nothing. This is what a program runs with when nothing's to be recorded; each call costs one branch. With a [`NoTape`](#leaving-it-out) it costs nothing |
| `Tape.record(about: [], most: 16777216, scopes: [])` | Writes down what it's given, and keeps `most` bytes of it, in parts of up to 64 KB, with the part that's being written on top. `about` is for what's needed to run it again, such as a version, a seed or settings, and `about(key)` gives it back. With `scopes`, it writes down only the names whose part before the first `.` is one of them, as `["net"]` does `net.receive`, and a replay asks for the rest again. Checkpoints are always kept |
| `Tape.play(log) -> Tape ! LogError` | Plays one back |
| `number(name, ask) -> u64`, `bytes(name, ask) -> List<u8>` | Something from outside |
| `secret(name, ask) -> List<u8>` | The same for what a log mustn't hold, such as a password: it keeps only that it was asked for, and a replay asks again |
| `media(name, ask) -> List<u8>` | The same for pictures and sound: it keeps how long they were and their CRC-32, not what was in them. A replay asks again, and compares the two |
| `check(name, value)`, `check_bytes(name, value)` | Something worked out, which a replay compares |
| `checkpoint(state)` | The whole state, which a replay can start from: `starts_from()` gives it |
| `ended()` | Panics in a replay that has more to come |
| `is_on()`, `is_recording()`, `is_playing()` | What the tape does, for work that's only needed for it: `if tape.is_on() { tape.check("state", hash(world)) }` |
| `log() -> List<u8>`, `save(path)` | The log, and writes it to a file |
| `events()` | How many events there were so far, those that no longer fit in memory too |
| `first_difference(a, b) -> Difference?` | Where two logs first differ: which `event`, from 0, and what it `was` in the first and `is` in the second. `none` if they don't |
| `save_on_panic(path, tape, body)` | Runs `body` with the tape, and saves the log only if it panics and the tape records |
| `recorded(path, about, body, always: false, most: 16777216, scopes: [])`, `recorded_value(...)` | The same with a tape of its own, for [`calx replay`](#from-the-command-line) to run it again. With `always` the log is saved however it ends. `most` and `scopes` are as for `Tape.record`. `recorded_value` gives back what `body` gives |
| `summary(log) -> Summary ! LogError` | What a log holds: what it's `about`, its first event and how many there are, and how many of each name |

## What a log keeps

Nothing is written down but what's given to the tape. A log starts with its version, has a checksum for each part, and holds each number and each run of bytes as what changed since the last of the same name. A log that's cut short, damaged, or of another version isn't played: `Tape.play` gives a `LogError` that says which. It looks at every event first, so a log whose checksums are right but whose contents aren't, from a program that writes them wrongly, is refused in the same way rather than halfway through a replay.

What a program is told and what it decides all come down to a number or bytes:

| What | Asked for with |
| --- | --- |
| A seed | `about`, or `number("seed", \|\| ...)` before the first use |
| The time | `number("clock", \|\| clock.nanos())` |
| A choice between several, such as whose turn it is | `number("turn", \|\| ...)`, giving which |
| How something went, such as a read that can fail | `number("read", \|\| ...)`, giving 0 or the error's number, and `bytes` for what was read |
| A message or a packet | `bytes("packet", \|\| ...)` |
| A jump, such as a new place to play from | `number("seek", \|\| ...)` |
| Something a device says, such as that it was unplugged | `number("device", \|\| ...)`, giving which |
| A picture or a run of sound | `media("frame", \|\| ...)` |
| A password or a key | `secret("key", \|\| ...)` |

An event takes two bytes and what changed since the last of its name: 2 bytes for a small number, 5 for a clock in nanoseconds that ticks evenly, 10 or 11 for a hash, 6 for a run of `media`, and for bytes about as many as differ. A program that asks for ten things in each of 60 ticks a second writes 1 to 5 KB a second.

A tape that's full drops its oldest parts. A replay then starts from the first `checkpoint` that's left, and with none left, `Tape.play` says so. So `most` has to hold a checkpoint and what comes until the next. A server that makes one now and then keeps its last minutes in a set amount of memory, and `save_on_panic` writes them down only when something goes wrong.

A log doesn't record the order threads went in. A [`parallel for`](../reference/parallel.md) gives the same in any order, so it needs none; for a program's own threads, record what each receives from its queue, or find the order with [`std.schedule`](schedule.md).

[`@deterministic`](../reference/attributes.md#effects) on a function says at compile time that it asks for nothing from outside, so that all it needs is what it's given.

## What a log doesn't give away

A log is often sent to somebody else, so it holds what was given to the tape, the names, what's in `about` and the panic, and nothing it found by itself. Of a file's place it holds the name and not the folders. A panic's message can have a place in it too, such as `can't open /home/ann/notes/list.txt`; the log has `<path>` there, and a replay compares the messages that way, so that it's the same panic in another folder or on another computer. Where the panic was is the file's name, its line and its column, without folders. The panic itself still says all of it where it's printed.

Where a path ends is a guess when there are spaces after it. Of `can't open /home/ann/Ann's tax 2025.txt` the log keeps `can't open <path> tax 2025.txt`, and of `/srv/x gave text/html` only `<path>`, so a replay that gave `text/css` there counts as the same. Put quotes around a path in a message, and just that is left out. A path from the folder the program is in, such as `notes/list.txt`, is kept.

What the program gives the tape is written as it is. Use `secret` for a password and `media` for what somebody would see or hear.

## Leaving it out

`NoTape` has the methods a program calls on its tape, those of the interface `Taped`, and does nothing in them but ask. With the type named in one place, that place decides if the program has a log at all:

```calx
import std.replay.{NoTape}

// `Tape` here for a program that keeps a log.
type Trace = NoTape

fn tick(trace: mut Trace, clock: u64) -> u64 {
    let now = trace.number("clock", || clock)
    trace.check("now", now)
    return now
}

fn main() {
    var trace = Trace.off()
    println("{tick(mut trace, 5)} {trace.is_on()}")    // out: 5 false
}
```

A release build of that has no call to a tape in it and none of the names.

## From the command line

`recorded` writes the log of a run that panicked, and [`calx replay`](../reference/command.md#playing-a-log) runs the program again with it:

```calx
import std.env.{args}
import std.replay.{Tape, recorded}

fn guess(tape: mut Tape) {
    let said = tape.number("guess", || if args().is_empty() { 7 } else { u64.parse(args()[0].copy()) ?? 0 })
    assert(said != 13, "{said} is unlucky")
    println("{said} is fine")    // out: 7 is fine
}

fn main() {
    recorded("crash.log", [("version", "3")], guess)
}
```

```text
$ calx run guess.calx -- 13
panic at guess.calx:6:5: assertion failed: 13 is unlucky
...
$ calx replay crash.log guess.calx
panic at guess.calx:6:5: assertion failed: 13 is unlucky
...
the same: 1 event, and the same panic, `assertion failed: 13 is unlucky`
```

The program needs no argument the second time: what it was told is in the log. The panic's place is printed as it happens, and the panic then goes on from `recorded`. After the mistake is mended, `calx replay` says that it panicked then and doesn't now, and exits with 1.

The same panic says the same at the same place. Many mistakes say the same, such as two `assert`s without a message, so a panic on another line is a difference, and `calx replay` says both places. An edit above the line moves it, and that counts too.

If a key appears more than once in `about`, the first value is the one `Tape.about` returns and `calx replay` shows and compares.

A run can end while it asks for something, as with `tape.bytes("settings", || read(path)!)` when the file isn't there. The log says what was being asked for, and a replay ends with the same panic when it comes to that, without asking: the file may be there by now. Only what ends the run is kept that way. A program that catches such a panic and goes on should give the failure as a value instead, as [the table above](#what-a-log-keeps) does for a read that can fail: the log doesn't have it, and if the run then ends with another panic before it comes to the tape again, takes that one for it.

The call that plays the log is the one whose `path` ends in the name the log was written with, in the same test if it was in one. If the program calls `recorded` with that name several times, it's the one that wrote the log, such as the third, which the log has as `replay.call`. On several threads, or in a `parallel for`, where calls aren't counted, use another name for each call: which is third can differ. A program that this one starts doesn't play the log once this one does. With the whole name of a test after the program's, `calx replay crash.log tests.calx other` plays it in that test instead. The rest of the program runs as it always does, but never writes a log over the one that's played.

A log holds the file's name and not the folders it was in, what's in `about`, the name of the test, and what was given to the tape. Its own keys in `about` are `log`, `test`, `panic`, `panic_at`, `panic_asking` and all that start with `replay.`, and `recorded` panics if the program gives one of them. `calx replay` with two logs compares the rest of `about` as well: two runs with the same events and another seed aren't the same.

When playing a log with `recorded` or `recorded_value`, put `abi` or `version` in the program's `about` to require an exact match before the body runs. For example, `[("abi", "2")]` refuses both an older log without that key and a log made for ABI 1. A missing or different value ends `calx replay` with 3. The first value for each key counts. Leave out a key to accept any value for it. Ordinary settings such as the seed can still come from the log. These are the program's own compatibility tags. The tape format has its own version, and direct users of `Tape.play` check application tags themselves with `about`.

`calx replay` ends with 0 for the same, 1 for a difference and 3 for a log that can't be played, which it says in one line.
