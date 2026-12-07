---
title: std.ogg
description: Ogg files, the container of Opus, Vorbis and FLAC - pages read and written with their CRCs as libogg does it, and the packets they carry put back together.
---

# `std.ogg`

Ogg files, the container Opus, Vorbis and FLAC are kept in. A file is a run of pages, each a piece of one logical stream with a CRC, and the packets of each stream are spread over its pages. `pages` and `packets` read them as libogg reads them, and a `Writer` writes a stream's packets into pages as libogg does. [std.opus](opus.md) reads and writes Ogg Opus files on it.

```calx
import std.ogg.{Writer, packets, pages}

fn main() ! Error {
    var w = Writer.new(42)
    w.add(String("first").to_bytes(), 0)
    w.flush()
    w.add([7u8; 300], 960)
    w.add(String("last").to_bytes(), 1920, true)
    let bytes = w.finish()

    for p in try pages(bytes) {
        println("page {p.sequence}: {p.lacing.len()} segments, granule {p.granule}, last {p.last}")
    }
    // out: page 0: 1 segments, granule 0, last false
    // out: page 1: 3 segments, granule 1920, last true
    for k in try packets(bytes) {
        println("{k.data.len()} bytes, granule {k.granule}")
    }
    // out: 5 bytes, granule 0
    // out: 300 bytes, granule -1
    // out: 4 bytes, granule 1920
}
```

## Reading

| Function | Gives |
| --- | --- |
| `pages(bytes)` | Each page, as libogg's `ogg_sync_pageout` finds them: where `OggS` starts a page whose CRC is right, past anything between, such as a broken page. A page cut off by the end is left out. Fails if the bytes don't start with a page |
| `packets(bytes)` | Each stream's packets, put back together from its pages as `ogg_stream_packetout` does, in the order they end. Where a page is missing, the packet it was part of is left out |
| `packets_of(pages)` | The same, from pages already read |
| `is_ogg(bytes)` | Whether they start with `OggS` |
| `crc(bytes)` | Ogg's CRC: CRC-32 with the polynomial 0x04c11db7, most significant bit first, from 0 and not inverted |

| `Page` | Is |
| --- | --- |
| `serial` | The logical stream it belongs to |
| `sequence` | Its number in its stream, from 0 |
| `granule` | Where its stream is after the last packet that ends on it, in units its codec sets, or -1 if none does: Opus counts samples at 48 kHz |
| `first`, `last` | Whether it starts or ends its stream |
| `continued` | Whether its first segment goes on with a packet from the page before |
| `lacing`, `body` | Each segment's length, and the segments; a packet ends at a segment shorter than 255 |

A `Packet` has its `serial` and `data`, the `granule` of its page if it's the last packet to end there and -1 if not, and whether it's the `first` or `last` of its stream.

## Writing

A `Writer` writes one logical stream. A page holds up to 255 segments, and a packet too long for what's left of one goes on over the next.

| Method | Does |
| --- | --- |
| `Writer.new(serial)` | A writer for the stream numbered `serial` |
| `w.add(packet, granule, last = false)` | Adds a packet that ends at `granule`. With `last` it's the stream's last, and its page ends the stream |
| `w.flush()` | Ends the page, so the next packet starts a new one |
| `w.segments()` | How many segments the page being made has |
| `w.take()` | The bytes of the pages done since the last `take`, to write to a file as they come |
| `w.finish()` | Ends the page and gives every byte not yet taken |
