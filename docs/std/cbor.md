---
title: std.cbor
description: Encode and decode CBOR values and read a sequence one item at a time with explicit size and depth limits.
---

# `std.cbor`

The module reads and writes [CBOR data items](https://www.rfc-editor.org/rfc/rfc8949.txt). `decode` checks that its input contains exactly one item. Use `decode_next` for a [CBOR sequence](https://www.rfc-editor.org/rfc/rfc8742.txt), where the items follow each other without separators.

```calx
import std.bytes.{hex}
import std.cbor.{Limits, Value, decode, decode_next, encode}

fn main() {
    let first = Value.Array([Value.Text("ok"), Value.integer(-2)])
    var wire = encode(first)!
    println(hex(wire))    // out: 82626f6b21
    println("{decode(wire)! == first}")    // out: true

    wire.extend(encode(Value.Bytes([0, 255]))!)
    var at = 0usize
    let limits = Limits { bytes: 5, values: 3 }
    let item = decode_next(wire, mut at, limits)!
    println("{item == some(first)} {at}")    // out: true 5
    let next = decode_next(wire, mut at, limits)!
    println("{next == some(Value.Bytes([0, 255]))} {at}")    // out: true 8
    println("{decode_next(wire, mut at)! == none}")    // out: true
}
```

## Values

| `Value` variant | Meaning |
| --- | --- |
| `UInt(u64)`, `Neg(u64)` | A nonnegative integer or a negative integer represented by its argument. `Neg(n)` means −1 − n, so `Neg(0)` is −1 and `Neg(u64.MAX)` is −2⁶⁴. |
| `Bytes(List<u8>)`, `Text(String)` | Arbitrary bytes or UTF-8 text. Even empty byte and text strings remain distinct. |
| `Array(List<Value>)`, `Map(List<(Value, Value)>)` | An ordered array or a list of key/value pairs. Keys can be any CBOR item. |
| `Tag(u64, Box<Value>)` | A tag number and its single child. |
| `Bool(bool)`, `Null`, `Undefined`, `Simple(u8)` | The four named simple values have dedicated representations. `Simple` accepts codes 0 through 19 and 32 through 255. |
| `Float16Bits(u16)`, `Float32(f32)`, `Float64(f64)` | IEEE 754 values at their encoded width. Half precision uses its 16 raw bits. |

`Value.integer(n: i64)` constructs either integer variant. `item.as_i64()` returns `none` if the item is outside the signed 64-bit range or has another type. Large numbers represented with semantic tags keep their tag and payload.

## Reading and writing

All three functions take a final optional `limits: Limits = Limits {}` argument and fail with `CborError`. Its `at` field is a zero-based position in the input or the output being built. Its `message` describes what went wrong.

| Function | Result |
| --- | --- |
| `encode(item: Value) -> List<u8> ! CborError` | Emits definite lengths and the shortest argument for each integer, length and tag. It preserves map order and floating-point width. |
| `decode(data: List<u8>) -> Value ! CborError` | Reads one owned value. Empty input and trailing bytes fail. |
| `decode_next(data: List<u8>, at: mut usize) -> Value? ! CborError` | Reads one item at `at` and advances past it on success. Returns `none` only at the exact end, including an empty sequence. An invalid offset, incomplete item or other error leaves `at` unchanged. |

The decoder accepts wider integer and length arguments, indefinite arrays and maps, and chunked byte and text strings. All chunks must have the same string type and a definite length. Each text chunk must be valid UTF-8 by itself. Chunk boundaries disappear in the returned value.

## Limits and scope

- `bytes` defaults to 16 MiB of encoded data, including headers and breaks.
- `values` defaults to 262,144. Each item, map key, tag, tagged child and individual string chunk counts. Break markers cost a byte but no value.
- `depth` defaults to 64 and cannot exceed 64. Each enclosing array, map and tag consumes one level. A limit of zero still permits plain integers and strings.

These limits apply separately to each item read by `decode_next`. The caller supplies the input buffer and sets any aggregate limit on a whole sequence. The decoder checks lengths and counts before converting them to platform sizes. It avoids reserving memory based on a declared count alone.

Map pairs retain their input order and any repeated keys. Applications that require unique keys must check them using their own key equivalence rules. The module checks framing and UTF-8. It leaves tag-specific validity to the application and does not enforce a deterministic encoding profile.
