---
title: std.zip
description: Zip archives read from memory or an open file and written in memory - stored and deflated entries, Zip64, Unix file modes, and extracting to a folder that no path can climb out of.
---

# `std.zip`

Zip archives, read from memory or an open file as Java's `ZipFile` reads them, and written as `zip` writes them. Calcite reads Mojang's server jar with it, and Calx's updater reads its Windows releases.

```calx
import std.zip.{Writer, Zip}

fn main() {
    var w = Writer.new()
    w.add("notes/hello.txt", "hello hello hello hello".to_bytes())
    w.add("bin/run", "#!/bin/sh".to_bytes(), level: 9, mode: 0o755)
    w.add_dir("empty")
    let bytes = w.finish()
    println("{bytes.len()} bytes")    // out: 324 bytes

    let z = Zip.open(bytes)!
    for e in z.entries() {
        println("{e.name} {e.size} {e.mode == 0o755} {e.is_dir()}")
    }
    // out: notes/hello.txt 23 false false
    // out: bin/run 9 true false
    // out: empty/ 0 true true
    let text = z.read_named("notes/hello.txt")!
    println(String.from_utf8(text) ?? "not UTF-8")    // out: hello hello hello hello
    match z.read_named("missing") {
        ok(_) => println("found it"),
        err(e) => println(e),    // out: no entry missing
    }
}
```

To work with a file, read it with [`std.fs.read`](fs.md) or open it with [`ZipFile`](#from-an-open-file), and write the archive with `std.fs.write`.

## Reading

| Item | Gives |
| --- | --- |
| `Zip.open(bytes: own List<u8>) -> Zip ! String` | The archive, read from its central directory, or why it can't be. The archive keeps the bytes |
| `Zip.walk(bytes: own List<u8>) -> Zip ! String` | The files read one after another from the start, for a stretch of an archive without its central directory, as Java's `ZipInputStream` reads. A file whose sizes are only in the data descriptor after it, as `ZipOutputStream` writes a deflated one, is inflated to find where it ends, and again when it's read: none is kept inflated |
| `z.entries() -> List<Entry>` | Its files and directories, in the central directory's order |
| `z.len() -> usize`, `z.name(i: usize) -> String` | How many there are, and the path of one |
| `z.find(name: String) -> usize?` | The index of the entry at `name`. A later entry of the same name wins |
| `z.read(i: usize) -> List<u8> ! String` | What entry `i` holds, inflated and checked against its CRC-32 |
| `z.read_named(name: String) -> List<u8> ! String` | What the entry at `name` holds |
| `z.extract(to: String) ! String` | Writes every entry into the folder `to`, making folders on the way, and gives each file its mode where the archive has one |
| `z.into_bytes() -> List<u8>` | The bytes `open` or `walk` was given, unchanged and not copied, for code that reads the archive's records itself or keeps the bytes after reading the archive. It takes the archive with `own` |

`Entry` has `name: String`, which ends with `/` for a directory; `size: usize`; `mode: u32`, the permission bits when it was archived on Unix, or 0; and `modified: DateTime` ([std.time](time.md)), local to whoever archived it, to two seconds. `e.is_dir()` says whether it's a directory. For code that reads the archive's bytes itself, it also has what Python's `ZipInfo` has: `method: u16`, 0 for stored or 8 for deflated; `crc: u32`, the CRC-32 that `read` checks; `compressed: usize`, how many bytes its data takes; and `offset: usize`, where its local header starts.

- **Errors** are Java's `ZipException` messages, such as `invalid CEN header (bad signature)`, so a server can log what vanilla logs.
- **Methods:** stored (0) and deflated (8). Anything else, and encrypted entries, are errors.
- **Zip64** is read wherever an archive uses it: sizes and offsets past 4 GiB, and more than 65,535 entries.
- **Extracting is safe from hostile archives.** Before writing anything, `extract` checks every path and fails if one is absolute, names a drive, or has a `..` that climbs out of `to`. Backslashes count as separators, since some Windows tools wrote them.

## From an open file

`ZipFile` reads an archive without loading it, as Python's `zipfile.ZipFile(path)` does: it keeps the list of entries in memory, and reads an entry's data from the file when it's asked for. So reading one small file in an archive of 512 MiB takes memory for that file and the list, not for the archive.

```calx
import std.fs.{open_read, remove_dir_all, temp_dir, write}
import std.zip.{Writer, ZipFile}

fn main() {
    let dir = temp_dir()!
    var w = Writer.new()
    w.add("plugin.toml", "id = \"homes\"".to_bytes())
    w.add("assets/map.bin", [7u8; 100000].to_list(), level: 0)
    write("{dir}/homes.zip", w.finish())!

    let z = ZipFile.open(open_read("{dir}/homes.zip")!)!
    println("{z.len()} {z.name(1)}")    // out: 2 assets/map.bin
    println(String.from_utf8(z.read_named("plugin.toml")!)!)    // out: id = "homes"
    z.close()!
    remove_dir_all(dir)!
}
```

| Item | Gives |
| --- | --- |
| `ZipFile.open(file: own File) -> ZipFile ! String` | The archive in a [`File`](fs.md#files-kept-open), such as `open_read` gives, or why it can't be read, and then the file is closed |
| `z.entries()`, `z.len()`, `z.name(i)`, `z.find(name)`, `z.read(i)`, `z.read_named(name)`, `z.extract(to)` | What they give for a `Zip`, with the same checks and the same errors |
| `z.into_file() -> File` | The file it was opened from, still open. It takes the archive with `own` |
| `z.close() ! String` | Closes the file. It takes the archive with `own` |

- **It's a [handle](../reference/ownership.md#handles)**, as `File` is: it can't be copied, and its file is open until `close`.
- **The file must stay as it is while it's open.** The entries are the ones it had when it was opened. An entry whose bytes changed after that fails one of the checks, such as its CRC-32, and a file that got shorter fails with `can't read`.
- **One thread at a time** may read from it, since reads move the file's place. Threads that each open the file read side by side.
- **Reading an entry** takes memory for its compressed data and for what it holds, or only the latter if it's stored.
- `walk` needs the bytes in memory.

## Writing

| Item | Does |
| --- | --- |
| `Writer.new() -> Writer` | An empty archive |
| `w.add(name: String, bytes: List<u8>, level: u32 = 6, mode: u32 = 0o644)` | Adds a file deflated at `level`, from 1, fastest, to 9, smallest, or stored with 0, with the permission bits `mode` |
| `w.add_dir(name: String)` | Adds a directory, with mode `0o755`. The name gets its `/` if it hasn't got it |
| `w.set_time(at: DateTime)` | Dates the entries added after it, to two seconds, between 1980 and 2107 |
| `w.finish() -> List<u8>` | The archive, with its central directory |

- **The same files make the same bytes.** Entries are dated 1980-01-01 00:00 until `set_time` says otherwise, so an archive built twice is identical, which keeps hashes and caches stable.
- **A file deflate can't shrink is stored.**
- **Modes survive.** Each entry is marked as made on Unix, with its mode in the external attributes, so `unzip` and Python's `zipfile` restore `0o755`.
- **Names are UTF-8**, and say so with the flag that `unzip`, Windows' Explorer and bsdtar honor.
- **Zip64** is written only where it's needed: a file of 4 GiB or more, an offset past 4 GiB, or more than 65,535 entries.

`std.zip` is written in Calx over [std.zlib](zlib.md): [std/zip.calx](../../std/zip.calx). Python's `zipfile` and bsdtar read what it writes, Zip64 included.
