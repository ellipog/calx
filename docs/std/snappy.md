---
title: std.snappy
description: Compress and decode raw Snappy blocks or framed streams with an explicit limit on decoded bytes.
---

# `std.snappy`

Choose the format that the file or protocol specifies. A [raw Snappy block](https://github.com/google/snappy/blob/main/format_description.txt) starts with its decoded length. A [framed stream](https://github.com/google/snappy/blob/main/framing_format.txt) starts with an identifier and carries a checksum for each data chunk.

## Raw blocks

```calx
import std.snappy.{compress, decompress, validate}

fn main() {
    let data = "xababab".to_bytes()
    let block = compress(data)!
    println("{validate(block, 64)!}")    // out: 7
    let back = decompress(block, 64)!
    println(String.from_utf8(back) ?? "bad")    // out: xababab
}
```

| Function | Result |
| --- | --- |
| `compress(bytes: List<u8>) -> List<u8> ! Error` | One raw block. The decoded length must fit in 32 bits. Small or incompressible inputs can grow. |
| `validate(bytes: List<u8>, limit: usize) -> usize ! Error` | Checks the entire block and returns the decoded length without allocating an output buffer. |
| `decompress(bytes: List<u8>, limit: usize) -> List<u8> ! Error` | Checks the block, reserves space for its decoded bytes and decodes it. No partial output is returned on error. |

Choose `limit` according to the size the application expects. A block that decodes to exactly that many bytes is accepted. Zero accepts only empty output. The decoder checks the length against the limit before reading any tags, then validates every literal and copy before allocating output. Calling `validate` separately is useful when you only need the size or validity of a block. The decoder already does this work.

The encoder searches up to 65,535 bytes back using a table of at most 16,384 positions. The decoder accepts all three copy encodings, including 32-bit offsets. Copies may overlap. For example, a literal `xab` followed by a four-byte copy from two bytes back yields `xababab`.

## Framed streams

```calx
import std.snappy.{compress_frame, decompress_frame}

fn main() {
    var stream = compress_frame("first ".to_bytes())!
    stream.extend(compress_frame("second".to_bytes())!)
    let back = decompress_frame(stream, 12)!
    println(String.from_utf8(back) ?? "bad")    // out: first second
}
```

| Function | Result |
| --- | --- |
| `compress_frame(bytes: List<u8>) -> List<u8> ! Error` | A complete stream. Each chunk stores up to 65,536 decoded bytes, compressed when that saves space. An empty input produces just the identifier. |
| `decompress_frame(bytes: List<u8>, limit: usize) -> List<u8> ! Error` | The concatenated output, after checking each chunk's size and masked CRC-32C. The limit applies to the whole output, including concatenated streams. |

Both functions take the entire input in memory. The decoder accepts repeated valid identifiers and skips padding and reserved skippable chunks. It rejects unknown required chunk types. The checksum covers the decoded data. A stream ends at a chunk boundary, so a missing final chunk cannot be detected from the remaining bytes alone.

## Errors

| Error | Meaning |
| --- | --- |
| `Error.TooLong` | Data exceeds the requested limit, the format's size range, the 65,536-byte decoded chunk limit or the target's byte list capacity. |
| `Error.Truncated` | Input ends before a required header, chunk, length, literal, offset or block is complete. |
| `Error.Corrupt` | Invalid block data, trailing bytes in a raw block, a bad stream identifier or an unsupported required chunk type. |
| `Error.Checksum` | A chunk's checksum doesn't match what it decompresses to. |

A raw block has no checksum. Changes that still form a valid block can produce different output without an error. Use the surrounding format's integrity check when reading stored or transmitted data.
