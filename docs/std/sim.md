---
title: std.sim
description: A clock, chance, files and a network as interfaces, with the system's own and ones a test decides, down to a full disk, a power cut and a lost packet.
---

# `std.sim`

The world outside a program as interfaces, with the system's own and ones that a test decides. Code that takes a `Clock` in place of reading the system's runs with a `VirtualClock` in a test, where an hour passes at once and every run is the same.

```calx
import std.sim.{Clock, Files, MemoryFiles, Never, VirtualClock}

// Tries again after 1, 2, 4... seconds.
fn read_when_there<C: Clock, F: Files>(clock: mut C, files: mut F, path: String) -> List<u8>? {
    var wait: u64 = 1000000000
    for _ in 0..5 {
        match files.read(path) {
            ok(bytes) => return some(bytes),
            err(_) => clock.wait(wait),
        }
        wait *= 2
    }
    return none
}

fn main() {
    var clock = VirtualClock {}
    var files = MemoryFiles.new()
    println("{read_when_there(mut clock, mut files, "config") == none} {clock.now / 1000000000} s")
    // out: true 31 s

    files.write("config", [1, 2, 3])!
    var luck = Never {}
    files.crash(mut luck)
    println("{files.list("")!}")    // out: [config]
}
```

Nothing made sure of the file, but with `Never` no change is lost in the power cut.

The type is known where the code is compiled, so calling through one of these costs what calling the system does, and a program that only uses the system's has nothing of the others in it.

| Interface | The system's | A test's |
| --- | --- | --- |
| `Clock`: `nanos()`, `unix_ms()`, `wait(nanos)` | `SystemClock`, which is `unsafe` to make, as reading the clock is | `VirtualClock`, which stands still until it's waited on or told to `advance(nanos)` |
| `Files`: `read`, `write`, `append`, `sync`, `rename`, `remove`, `make_dir_all`, `list` | `SystemFiles` | `MemoryFiles`, and `FailingFiles` around another |
| `Packets`: `send(from, to, bytes)`, `receive(at) -> Packet?`, which has `from`, `to` and `bytes` | none | `SimNet` |
| `Chances`: `of(n)`, one of the numbers below `n` | [`Random`](random.md) | `Never`, for which nothing goes wrong, and `std.schedule`'s `Every` |

## What goes wrong

A `Chances` decides it. With a `Random` it follows from a seed, so a run that fails can be made again. With [`Every`](schedule.md), a check tries each thing that can go wrong, in a run of its own.

- **`MemoryFiles.crash(luck)`** takes the power away: of what wasn't given to `sync`, `luck` decides how much is still there. It loses as much as a journaling file system can. Names and folders change in the order they were changed in, with some of the last changes missing, and syncing any file makes sure of the ones before. A file whose name is there can hold less than was written. A `write` puts new bytes in place of the old: until that file is given to `sync`, it can come back with the old ones, with some of the new ones, or empty. Of one that's written more than 8 times without a `sync`, that's what was synced or one of the last contents, not every one between.
- **`MemoryFiles.room`** is how many bytes the files may hold together, and `used()` how many they do. A write that needs more writes what fits, then fails as a full disk does.
- **`FailingFiles { files, luck, one_in }`** fails one call in `one_in`. A `write` or `append` that fails has written part of it, or nothing, and a `write` may have left the file as it was.
- **`SimNet { luck, weather }`** has a `Weather`, in which nothing goes wrong unless it says so. It delays packets by between `weather.least` and `weather.most` nanoseconds, so they can come out of order, loses one in `lost_one_in`, and brings one in `twice_one_in` twice. `cut(a, b)` and `mend(a, b)` split two places and join them again. Its time moves with `advance_to(now)`, and `next_due()` says when the next packet comes. `sent` counts the packets, so right after a `send` it's that packet's number, and `cancel(number)` takes back what hasn't come yet, as a sender that stops waiting does; it says how many it took back.

This finds the save that a power cut breaks, by trying each amount that can be lost:

```calx
import std.fs.{FsError}
import std.schedule.{Every, explore}
import std.sim.{Files, MemoryFiles}

fn save<F: Files>(files: mut F, bytes: List<u8>, syncs: bool) ! FsError {
    try files.write("world.new", bytes)
    if syncs {
        try files.sync("world.new")
    }
    try files.rename("world.new", "world")
}

fn survives(syncs: bool) {
    var files = MemoryFiles.new()
    files.write("world", [1, 1])!
    files.sync("world")!
    save(mut files, [2, 2], syncs)!
    var luck = Every {}
    files.crash(mut luck)
    let after = files.read("world")!
    assert(after == [1, 1] or after == [2, 2], "the world is {after}")
}

fn main() {
    println("{explore(|| survives(true)).outcome}")    // out: Verified
    match explore(|| survives(false)).outcome {
        Failed { why, .. } => println("{why}"),    // out: assertion failed: the world is [2]
        _ => println("not found"),
    }
}
```

`Verified` here is about these files, not about any one disk or file system. The requests `MemoryFiles` turns down are the ones a system does, but which error it gives can be another, as it is between Windows and Linux. It turns down moving a folder onto an empty one, as Windows does, where Linux and macOS do it.
