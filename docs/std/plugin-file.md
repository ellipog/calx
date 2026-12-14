---
title: std.plugin.file
description: The head of a plugin library's descriptor, abi_version, struct_size, trusted_required and fuel, read from the library's bytes without loading or running it.
---

# `std.plugin.file`

Reads the head of the descriptor a [`calx build --plugin`](../reference/embedding.md#standalone-plugins-plugin) library carries, from the library's file or bytes, without mapping, loading or running it (CLX-662). The head's layout doesn't depend on the object format, so one reader covers ELF, PE and Mach-O, the formats `--plugin` builds, and a library built for one platform reads the same on another. Its [layout](../reference/embedding.md#reading-the-descriptor-without-loading-the-plugin) is in the embedding reference.

```calx
// plugin: score.calx
// file: main.calx
import std.env.{args}
import std.plugin.file.{read_head, read_head_file}

fn main() {
    let h = read_head_file(args()[0].copy())!
    println("abi {h.abi_version}, trusted_required {h.trusted_required}, fuel {h.fuel}")    // out: abi 1, trusted_required false, fuel true
    match read_head([0x7f, 0x45, 0x4c, 0x46]) {
        ok(_) => println("a head"),
        err(e) => println("{e}"),    // out: no plugin descriptor head
    }
}

// file: score.calx
@export_c
fn score(x: i32) -> i32 {
    return x + 1
}
```

## Items

| Item | Does |
| --- | --- |
| `read_head(bytes: List<u8>) -> Head ! HeadError` | The head in a whole library's bytes |
| `read_head_file(path: String) -> Head ! HeadError` | The head in the file at `path`, read 64 KiB at a time, so a big file doesn't take its size in memory |
| `Head` | `layout`, `abi_version`, `struct_size` (`u32`), `trusted_required`, `fuel` (`bool`), and `at`, where the head starts in the file (`u64`) |
| `HeadError` | Why there's no head, below. It shows as the words in the table |

| `HeadError` | Shows as | When |
| --- | --- | --- |
| `NotFound` | `no plugin descriptor head` | No magic: not a plugin library, or one built by a calx before CLX-662 |
| `Repeated(a, b)` | `the plugin descriptor head is there twice, at A and B` | The magic more than once, at `a` and `b`, the first two |
| `Truncated(at)` | `the plugin descriptor head at AT is cut short` | The bytes end inside the head |
| `UnknownLayout(n)` | `unknown plugin descriptor head layout N` | A layout from a newer calx |
| `BadFlag(at)` | `the plugin descriptor head at AT has a flag that isn't 0 or 1` | `trusted_required` or `fuel` is another byte |
| `Unreadable(why)` | what the system said, as `can't read PATH: not found` | `read_head_file` couldn't open or read the file |

- Nothing here maps, loads or calls the library, and nothing it reads can make it panic: every read is checked against the end of the bytes, and anything that isn't a head comes back as a `HeadError`.
- Working memory doesn't grow with the input. `read_head` looks through the bytes it's given in place. `read_head_file` reads the file 64 KiB at a time into one buffer it reuses, then reads the 32 bytes of the head, so a file of any size reads in a little over 64 KiB.
- A library that reads plugin heads itself still holds one head: the module makes its magic as it runs, so the bytes aren't in its code twice.
- The values say how the library was built, as `calx_plugin_info()` gives them. They guard against mistakes, not against a library made to lie.
