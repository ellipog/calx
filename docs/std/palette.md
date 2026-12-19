---
title: std.palette
description: Minecraft's paletted containers - a chunk section's block states and biomes packed in longs, grown, sent, saved and loaded as Minecraft 26.3 does.
---

# `std.palette`

A chunk section holds 4,096 block states and 64 biomes. Minecraft keeps each set in a `PalettedContainer`: a short palette of the values that are there, and an index into it for each position, packed into longs by a `SimpleBitStorage`. The palette changes kind as it grows, and the client and region files get it as it is, so the bytes depend on which entries a palette has and in what order.

`std.palette` grows, sends, saves and loads containers as Minecraft 26.3 does. The bytes a client is sent and the palettes and longs a region file holds come out the same.

```calx
import std.palette.{Packed, PalettedContainer, Strategy}

fn main() {
    // Bedrock, dirt, dirt and grass, over air, in a registry of 35,723 block states.
    let blocks = Strategy.block_states(35723)
    var section = PalettedContainer.new(0, blocks)
    for x in 0..16 {
        for z in 0..16 {
            section.set(x, 0, z, 88)
            section.set(x, 1, z, 10)
            section.set(x, 2, z, 10)
            section.set(x, 3, z, 9)
        }
    }
    println("{section.bits()} {section.get(4, 1, 9)} {section.counts()}")    // out: 4 10 [(0, 3072), (88, 256), (10, 512), (9, 256)]

    // As a chunk packet sends it: the bits, the palette as added, then the longs.
    var sent: List<u8> = []
    section.write(mut sent)
    println("{sent.len()} {sent[0]} {sent[1]} {sent[2]} {sent[3]}")    // out: 2054 4 4 0 88

    // As a region file saves it: the palette in the order the values first appear.
    let saved = section.pack()
    println("{saved.palette}")    // out: [88, 10, 9, 0]
    if let longs = saved.data {
        println("{longs.len()} longs")    // out: 256 longs
    }
    let loaded = PalettedContainer.unpack(blocks, saved)!
    println("{loaded.get(4, 3, 9)}")    // out: 9

    match PalettedContainer.unpack(blocks, Packed { palette: [1, 2], data: none }) {
        ok(_) => println("loaded"),
        err(e) => println("{e}"),    // out: MissingData
    }
}
```

## Containers

| Item | Gives |
| --- | --- |
| `Strategy.block_states(states: u32) -> Strategy` | A section's block states, 16 × 16 × 16, from a registry of `states`. Panics if it's 0 |
| `Strategy.biomes(biomes: u32) -> Strategy` | A section's biomes, 4 × 4 × 4, from a registry of `biomes`. Panics if it's 0 |
| `strategy.size() -> usize`, `strategy.registry_size() -> u32` | 4,096 or 64, and the registry's size |
| `strategy.index(x: i32, y: i32, z: i32) -> usize` | Where a position is among the values: `y`, then `z`, then `x`, as Minecraft orders them. Panics unless each is inside the container |
| `PalettedContainer.new(value: u32, strategy: Strategy) -> PalettedContainer` | A container of `value` everywhere |
| `PalettedContainer.from_values(first: u32, strategy: Strategy, values: List<u32>) -> PalettedContainer` | The container `new(first, strategy)` becomes when `set_at` sets each index to its value in order: the same palette in the same order, at the same bits. It takes a pass to find the palette and one to pack the values, so it's much faster than setting them one by one. Panics unless there's a value for each index and each is in the registry |
| `c.recreate() -> PalettedContainer` | A container of the same strategy with the palette's first value everywhere, used or not, or ID 0 with no palette, as vanilla's `recreate` makes one to fill again |
| `c.get(x, y, z) -> u32`, `c.get_at(i: usize) -> u32` | The value at a position, or at an index |
| `c.set(x, y, z, value: u32)`, `c.set_at(i: usize, value: u32)` | Sets a value, growing the palette if it's new |
| `c.get_and_set(x, y, z, value: u32) -> u32`, `c.get_and_set_at(i, value) -> u32` | Sets a value, and gives the one it replaced |
| `c.bits() -> i32` | How many bits each value takes now |
| `c.map_into(table: List<u8>, out: mut List<u8>)` | Each value's byte in `table`, written over `out` in index order: `out[i]` is `table[c.get_at(i)]`. Each palette entry is looked up once, and with a 4-bit palette each byte of indices gives two bytes at once, so reading a whole section this way is much faster than `get_at` at each index. Panics unless `table` has an entry for each value that's there |
| `c.values_into(out: mut List<u32>)` | Writes every registry value in index order into `out`, reusing its capacity |
| `c.counts() -> List<(u32, usize)>` | Each value that's there and how many times, as Minecraft's `count` gives them: the palette's order, or by ID with no palette. Sections count their blocks and fluids with it. It counts straight from the longs, with no list of the values made |
| `c.write(out: mut List<u8>)` | Adds the container to `out` as `PalettedContainer.write` sends it |
| `c.write_aligned(out: mut List<u8>)` | As `write`, but a list of 5 to 7 bits a value is sent at 8, a byte a value, where the strategy's lists go up to 8 bits, as block states' do. A client reads a list of any of 5 to 8 bits and gets the same values, and a byte a value deflates smaller: on a real join's chunks, the packets come 4% smaller |
| `c.pack() -> Packed` | The container as `pack` saves it |
| `PalettedContainer.unpack(strategy: Strategy, packed: own Packed) -> PalettedContainer ! Error` | The container `unpack` reads from a region file's palette and longs |
| `Packed { palette: List<u32>, data: List<i64>? }` | A saved container: the palette, and the longs, which there are none of for a palette of one entry |

Values are registry IDs, so anything that isn't below the registry's size panics at the call, as an index or position outside the container does.

How the palette grows is Minecraft's, for each strategy:

| Values in the container | Block states | Biomes |
| --- | --- | --- |
| 1 | No bits: the palette is the one value | The same |
| 2 to 16 | 4 bits, a list | 1 to 3 bits for 2 to 8, a list |
| 17 to 256 | 5 to 8 bits, a list with a hash of its entries | — |
| More | No palette: each value is its ID, in as many bits as the registry's IDs need, 16 for 26.3's 35,723 states | The same past 8, 7 bits for 26.3's 65 biomes |

- A new value goes at the end of the palette. An entry stays when nothing refers to it any more, until the palette is full. Then the values move to a palette of the next size, added in index order, so it holds only those that are there, in the order they first appear.
- `write` sends a byte of the bits, then the palette as VarInts: the one entry's ID, or the count and the IDs, or nothing with no palette. Then come the longs, 8 bytes each, big-endian, with no count before them.
- `write_aligned` sends the same palette, and with 5 to 7 bits, 8 instead, then the values a byte each, 8 to a long, the first in its low byte, so each long's bytes are its values from the last to the first. Anything else it sends as `write` does.
- `pack` makes a new palette of the values in the order they first appear, from index 0 up. The longs use the bits a palette of that size has. With more values than a list holds, that's the fewest bits that number them all, so 300 block states take 9 bits on disk, not 16. It looks each entry of a palette up once, the first time its index comes, and packs the longs one at a time, not value by value; an entry the palette holds twice packs to one, the first. It reads the indices from the longs twice, with no list of them made: until every entry has come, for the new palette, whose size gives the bits, then to pack them.
- `from_values` works the palette out with nothing stored. A value the palette doesn't have is added while there's room. When there isn't, the palette `set_at` would move to lists the values set so far in the order they first come, then `first`, which is still at every index not yet set. Then each value is packed as its index in the last palette, a run of the same value looked up once.
- `unpack` gets the palette's kind from its size. With a palette, it keeps the longs as they are, including any bits above the values in each long, so they're sent as they were loaded. With no palette, it turns the indices into IDs, and only the values are kept.

Why a saved container doesn't load, as `Error`:

| Error | When | Minecraft |
| --- | --- | --- |
| `Empty` | The palette has no entries | Loads it, and fails when a value is read |
| `MissingData` | The palette has more than one entry and there are no longs | "Missing values for non-zero storage" |
| `Length { got: usize, expected: usize }` | There aren't as many longs as the values take | "Failed to read PalettedContainer: Invalid length given for storage, got: X but expected: Y" |
| `Index { at: usize, index: u32 }` | The value at `at` is an index past the palette's end | Loads it, and fails when the value is read or sent |

A palette of one entry ignores any longs, as Minecraft does. Where an entry appears twice in a palette, the first is the one later values find; Minecraft's hash palette finds one or the other by identity hash, which changes from run to run.

## Bit storage

`BitStorage` packs values of 0 to 32 bits each into longs, as `SimpleBitStorage` does: from each long's low bits up, as many whole values as fit, so none spans two longs. Heightmaps use it too, for 256 values of 9 bits in the overworld.

| Item | Gives |
| --- | --- |
| `BitStorage.new(bits: i32, size: usize) -> BitStorage` | `size` zeros. Panics unless `bits` is 0 to 32 and `size` at most 2^26. With 0 bits, there are no longs |
| `BitStorage.from_longs(bits: i32, size: usize, longs: own List<i64>) -> BitStorage ! Error` | The values packed in `longs`, kept as they are. Fails with `Length` unless there are as many longs as the values take |
| `s.bits() -> i32`, `s.len() -> usize` | The bits each value takes, and how many there are |
| `s.get(i: usize) -> u32`, `s.set(i: usize, v: u32)`, `s.get_and_set(i, v) -> u32` | One value. Panics unless `i` is below `len()` and `v` fits in the bits |
| `s.fill(v: u32)` | Sets every value to `v`, as Minecraft's `fill`, which spreads `v` by doubling: when the bits don't divide 64, the bits above each long's last value hold the low bits of one more `v` |
| `s.values() -> List<u32>`, `s.values_into(out: mut List<u32>)` | Every value, in order, into a new list or reusing `out`'s capacity |
| `s.longs() -> List<i64>`, `s.into_longs(own s) -> List<i64>` | The longs, copied or moved out |
| `s.longs_len() -> usize`, `s.longs_ptr() -> *const i64` | Number of packed longs, and a read-only pointer to them without copying (`unsafe`) |

- Finding a value's long divides by a multiply and a shift, as Minecraft does, with no division. That's exact for indices below 2^26, hence the limit on `size`.
- Values are `u32`, so 32 bits hold up to 2^32 − 1. Minecraft checks values as an `int`, so it holds only up to 2^31 − 1 there. Nothing Minecraft stores comes near: block states take 16 bits.

## Size

A server keeps two containers for each section of each chunk it holds, so their size is memory per chunk. Each number is kept in the width it needs: a `BitStorage` is 40 bytes besides its longs, a `Strategy` 8, and a `PalettedContainer` 112 besides its palette's entries and its longs. A chunk of 24 sections, each two containers and a few counts, then fits in a 6 KiB block, where it took 8 KiB when a container was 144 bytes. Reading and setting values is as fast as it was.

## Checked against Minecraft

The rig's `palette` probe (calcite/rig/PROTOCOL.md) runs a list of operations on a container or a storage and compares every result, byte for byte, with Minecraft 26.3's own `PalettedContainer` and `SimpleBitStorage`, through the same operations. Its 129 cases come from calcite/cases/palette/gen.py:

- the flat world's bottom section;
- values set one at a time past every size where a palette changes kind, for both strategies and registries from 1 value to 35,723;
- entries overwritten until the resize drops them;
- loads of every kind of palette from longs with random bits above the values, with the longs missing or the wrong length;
- random sets over spans of values that grow, with what's sent and saved looked at between them;
- every storage width from 1 to 32 bits.

All 129 match. The [tests](../../tests/std/palette.calx) hold Minecraft's bytes and orders.

`std.palette` is written in Calx: [std/palette.calx](../../std/palette.calx).
