---
title: std.msgpack
description: Read and write MessagePack values with byte and value limits.
---

# `std.msgpack`

`encode` and `decode` convert a value to and from the [MessagePack wire format](https://github.com/msgpack/msgpack/blob/master/spec.md). The input to `decode` must hold exactly one value. It fails on trailing bytes. Use `decode_next` to read consecutive messages from a buffer.

```calx
import std.bytes.{hex}
import std.msgpack.{Limits, MsgpackError, Value, decode, encode}

fn main() ! MsgpackError {
    let item = Value.Array([Value.Int(-1), Value.Binary([0, 255])])
    let limits = Limits { bytes: 1024, values: 64 }
    let data = try encode(item, limits)
    println(hex(data))    // out: 92ffc40200ff
    let read = try decode(data, limits)
    println("{read == item}")    // out: true
}
```

## Reading a sequence

`decode_next(data, mut at, limits)` starts at the zero-based byte offset `at`. It returns `some(value)` and advances `at` to the first byte after that value. A MessagePack nil gives `some(Value.Nil)`. Only the exact end of the buffer gives `none`.

```calx
import std.msgpack.{Limits, MsgpackError, Value, decode_next}

fn main() ! MsgpackError {
    let data: List<u8> = [0xc0, 0x92, 1, 2]
    let limits = Limits { bytes: 3, values: 3 }
    var at = 0usize
    let first = try decode_next(data, mut at, limits)
    println("{first == some(Value.Nil)} {at}")    // out: true 1
    let second = try decode_next(data, mut at, limits)
    println("{second == some(Value.Array([Value.UInt(1), Value.UInt(2)]))} {at}")    // out: true 4
    let end = try decode_next(data, mut at, limits)
    println("{end == none} {at}")    // out: true 4
}
```

An offset past the end, a partial value or a malformed value returns a `MsgpackError`. The cursor stays put, and the error offset counts bytes from the start of the buffer. If a read ends partway through a value, append the remaining bytes and retry at the same offset. The decoder reads that value again from its beginning.

## Values

| `Value` | Wire format |
| --- | --- |
| `Nil`, `Bool(bool)` | Nil and the two booleans |
| `Int(i64)`, `UInt(u64)` | Integers from −2⁶³ through 2⁶⁴ − 1 |
| `Float32(f32)`, `Float64(f64)` | Single and double precision |
| `Text(String)` | UTF-8 string, checked on read |
| `Binary(List<u8>)` | Arbitrary bytes |
| `Array(List<Value>)` | Ordered values |
| `Map(List<(Value, Value)>)` | Key and value pairs in wire order, including repeated keys and keys of any type |
| `Ext(i8, List<u8>)` | An extension type and its uninterpreted bytes, except type −1 |
| `Timestamp(i64, u32)` | Type −1, whole seconds from the Unix epoch and nanoseconds in that second |

Negative integers decode to `Int`. Zero and positive integers decode to `UInt`, even when a sender used a signed representation. An `Int(3)` therefore comes back as `UInt(3)`. The writer uses the shortest integer and length headers. Re-encoding a message with wider headers can change its bytes.

Use `Timestamp` for extension type −1. It reads and writes the 32-, 64- and 96-bit timestamp layouts. The writer chooses the shortest one that fits. Nanoseconds must be less than a billion. For example, half a second before the epoch is `Value.Timestamp(-1, 500000000)`. Use nonnegative extension codes for application data.

## Limits and errors

All three functions take an optional `Limits` as the last argument. The default `bytes` is 16,777,216 (16 MiB) and `values` is 262,144. Each container, key and value counts once. A map with one scalar key and one scalar value costs three. These limits apply to one encoded message at a time, so a caller reading a sequence must bound the total input separately. The decoded data can take more memory. Arrays and maps can nest at most 64 deep.

On failure, `MsgpackError.at` gives a zero-based byte offset and `message` says what went wrong. For example, a truncated payload points to its start. Both readers reject the reserved tag `0xc1`, invalid UTF-8, invalid timestamps and truncated values. They check declared container sizes against the remaining input and value budget before reading their contents.

Source is in [std/msgpack.calx](../../std/msgpack.calx).
