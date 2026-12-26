---
title: std.text.utf16
description: UTF-16 text, as Windows, Java, C# and JavaScript hold it - encode, a decode that refuses a lone surrogate and one that replaces it.
---

# `std.text.utf16`

Text as UTF-16 units, for Windows' `W` functions, and for a host in C#, Java or JavaScript. A rune up to U+FFFF is one unit, and one past it is two: a high surrogate, D800 to DBFF, and then a low one, DC00 to DFFF.

```calx
import std.text.utf16.{DecodeError, decode, decode_lossy, encode}

fn main() {
    var units = List<u16>()
    encode("Zoë \u{1F600}", mut units)
    println("{units}")    // out: [90, 111, 235, 32, 55357, 56832]
    println("{decode(units, 0, units.len())!}")    // out: Zoë 😀

    // Without its last unit, half a pair is left.
    _ = units.pop()
    match decode(units, 0, units.len()) {
        ok(s) => println(s),
        err(DecodeError.Unpaired(at)) => println("half a pair at {at}"),    // out: half a pair at 4
    }
    println(decode_lossy(units, 0, units.len()))    // out: Zoë �
}
```

| Item | Gives |
| --- | --- |
| `encoded_len(s: String) -> usize` | How many units `s` takes, as [`s.utf16_len()`](../reference/strings.md#javas-view-of-a-string) does |
| `encode(s: String, out: mut List<u16>)` | Adds `s` to the end of `out`, without a 0 after it |
| `decode(units: List<u16>, from: usize, to: usize) -> String ! DecodeError` | The text in `units` from offset `from` up to `to`. Panics if `from..to` isn't inside `units` |
| `decode_lossy(units: List<u16>, from: usize, to: usize) -> String` | The same, with U+FFFD for each surrogate without its other half |
| `DecodeError` | `Unpaired(at)`, with the offset of the first surrogate without its other half |
| `unsafe units_at(p: *const u16, n: usize) -> List<u16>` | A copy of the `n` units at `p` |
| `unsafe len_at(p: *const u16) -> usize` | How many units there are at `p` before the first 0 |

- **A lone surrogate** is something a Windows file name, a Java `String` or a JavaScript string can hold, but it isn't text, and UTF-8 has no bytes for it. `decode` refuses it, which is what a library should do with a name it has to find again, since two different names can read the same once it's replaced. `decode_lossy` is for text that's only shown.
- **The units are numbers**, in the machine's own byte order, which is little-endian on every system Calx builds for. For UTF-16 in a file or a packet, put each unit together from its two bytes in the order the format says, and skip a byte order mark, U+FEFF, which `decode` keeps as the rune it is.
- **U+0000** is a unit of 0, as any other rune is its own number. A function that takes text up to the first 0 sees only what's before it.

## Across the C ABI

An [`@export_c`](../reference/unsafe.md#calling-calx-from-c) function takes UTF-16 as a pointer and a count of units, as Windows' `PCWSTR` with a length, or C#'s `char*`:

```calx
// kind: staticlib
import std.text.utf16.{decode, units_at}

/// The runes in the `n` units at `p`, or -1 if they aren't UTF-16.
@export_c(on_panic: -2)
fn core_runes(p: *const u16, n: usize) -> i64 {
    let units = unsafe { units_at(p, n) }
    match decode(units, 0, n) {
        ok(text) => {
            var count = 0i64
            for _ in text.chars() {
                count += 1
            }
            return count
        },
        err(_) => return -1,
    }
}
```

To call a C function that wants a 0 at the end, `encode` the text, `push(0)` and pass `units.as_ptr()`. The test suite's [`tests/library/text_abi.calx`](../../tests/library/text_abi.calx) has a host that gives a library UTF-8 and UTF-16, good and bad, and gets UTF-16 back in a buffer of its own.

`std.text.utf16` is written in Calx: [std/text/utf16.calx](../../std/text/utf16.calx). Decoding and encoding matched Python's on 20,000 random lists of units, 15,076 of them with a lone surrogate.
