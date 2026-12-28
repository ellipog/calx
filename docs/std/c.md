---
title: std.c
description: C's names for its types, C strings, and opening a C library while the program runs, as Python's ctypes does, on Windows, Linux, macOS and iOS.
---

# `std.c`

C's names for its types, [strings as C has them](#c-strings), and [C libraries opened while the program runs](#opening-a-library), as Python's `ctypes` has them.

## C's types

Aliases for declaring C functions and [`@repr(c)` structs](../reference/unsafe.md#structs-c-reads) as a C header does. Each is the Calx type beside it, so a `c.int` is an `i32`, with nothing to convert.

```calx
import std.c

extern "C" fn strtoll(s: *const c.uchar, end: **c.uchar, base: c.int) -> c.longlong

@repr(c)
struct Sample {
    id: c.uint
    level: c.double
    size: c.size_t
}

fn main() {
    let digits: List<u8> = [52, 50, 0]
    println("{unsafe { strtoll(digits.as_ptr(), null_ptr(), 10) }}")    // out: 42
    println("{Sample { id: 1, level: 0.5, size: 8 }}")    // out: Sample { id: 1, level: 0.5, size: 8 }
}
```

| Item | Is | In C |
| --- | --- | --- |
| `c.schar`, `c.uchar` | `i8`, `u8` | `signed char`, `unsigned char` |
| `c.short`, `c.ushort` | `i16`, `u16` | `short`, `unsigned short` |
| `c.int`, `c.uint` | `i32`, `u32` | `int`, `unsigned int` |
| `c.longlong`, `c.ulonglong` | `i64`, `u64` | `long long`, `unsigned long long` |
| `c.float`, `c.double` | `f32`, `f64` | `float`, `double` |
| `c.size_t`, `c.uintptr_t` | `usize` | `size_t`, `uintptr_t` |
| `c.ssize_t`, `c.ptrdiff_t`, `c.intptr_t` | `i64` | `ssize_t`, `ptrdiff_t`, `intptr_t`, except on `wasm32`, where C's are 32 bits |

- **`char`** is `u8`, as Calx's own strings are bytes, so `const char*` is `*const u8`.
- **`long`, `unsigned long` and `wchar_t`** have no names here. `long` is 32 bits on Windows and 64 on Linux and macOS, and `wchar_t` is 16 on Windows and 32 elsewhere, so a name for one would be a different type on each. Write the width the system has: `i32` or `i64`, and `u16` or `u32`.

## C strings

`CStr` is a text's bytes and the zero byte that ends them, which `const char*` points at. It owns its memory. `CStrs` is several, as the `const char* const*` that a command's arguments are.

```calx
import std.c.{CStr, CStrs}

extern "C" fn strlen(s: *const u8) -> usize

@repr(c)
struct Device {
    name: [u8; 8]
}

fn main() {
    let title = CStr.new("héllo")!
    println("{unsafe { strlen(title.as_ptr()) }} {title.text()!}")    // out: 6 héllo
    println("{CStr.new("a\0b") == none}")    // out: true

    let device = Device { name: [71, 80, 85, 0, 0, 0, 0, 0] }
    println("{unsafe { CStr.read_at_most(device.name.as_ptr(), 8)!.text()! }}")    // out: GPU

    let layers = CStrs.new(["first", "second"])!
    println("{layers.len()} {unsafe { strlen(layers.as_ptr().read_at(1)) }}")    // out: 2 6
}
```

| Item | Does |
| --- | --- |
| `CStr.new(text) -> CStr?` | A copy of `text` for C, or none if it has a zero byte in it, where C would take it to end |
| `unsafe { CStr.read(p) } -> CStr?` | A copy of the text at `p`, up to its zero byte, or none if `p` is null |
| `unsafe { CStr.read_at_most(p, size) } -> CStr?` | The same, reading no more than `size` bytes, for a `char name[256]` in a struct |
| `s.len()`, `s.is_empty()` | How many bytes it has without the zero, as `strlen` counts them |
| `unsafe { s.as_ptr() } -> *const u8` | Its first byte, for C |
| `s.text() -> String?` | Its text, or none if it isn't UTF-8 |
| `s.text_lossy() -> String` | Its text, with U+FFFD in place of what isn't UTF-8 |
| `CStrs.new(texts) -> CStrs?` | Copies of a list of texts, or none if one has a zero byte in it |
| `xs.len()`, `xs.is_empty()` | How many there are |
| `unsafe { xs.as_ptr() } -> *const *const u8` | A pointer to the first of their pointers, which a null pointer ends |

`as_ptr` points into the value, so keep the `CStr` in a variable for as long as C uses the pointer: `f(CStr.new("a")!.as_ptr())` is right only if `f` doesn't keep it. A `CStrs` can be moved but not copied, since its pointers are to its own strings.

## Opening a library

A C library opened while the program runs, a `.dll` on Windows, a `.so` on Linux and a `.dylib` on macOS, and the addresses of the functions it exports, which [`p.to_fn<F>()`](../reference/unsafe.md#c-function-values) turns into functions Calx calls, as Python's `ctypes.CDLL(path)` and `lib.name` do (CLX-477). It's for a library the program finds only when it runs, such as one it downloaded, or one that's on some systems and not others. A library known when the program builds is linked instead, with an [`extern "C"` block](../reference/unsafe.md#c-functions). A Calx library, which `calx build --lib` builds, is opened with [`Library.open`](../reference/libraries.md), which checks the types of what it finds.

```calx
import std.c.{CLibrary}
import std.env.{os}

fn main() {
    let name = match os() {
        "windows" => "ucrtbase.dll",
        "macos" => "libSystem.dylib",
        _ => "libc.so.6",
    }
    let libc = unsafe { CLibrary.open(name)! }
    let abs = unsafe { libc.symbol("abs").to_fn<extern "C" fn(i32) -> i32>() }
    println("{unsafe { abs(-6) }}")    // out: 6
    println("{libc.has("abs")} {libc.has("no_such_function")}")    // out: true false
    match unsafe { CLibrary.open("no-such-library.dll") } {
        ok(_) => println("opened it"),
        err(e) => println("{e.starts_with("can't open no-such-library.dll: ")}"),    // out: true
    }
    unsafe { libc.close() }
}
```

| Item | Does |
| --- | --- |
| `unsafe { CLibrary.open(path) } -> CLibrary ! String` | Opens the C library at `path`. It fails with `can't open PATH: ` and the system's reason, such as that there's no such file, or that a library it needs isn't there |
| `unsafe { lib.symbol(name) } -> *u8` | The address of what the library exports as `name`, a function or data, or null if it exports nothing by that name |
| `lib.has(name) -> bool` | Whether the library exports `name` |
| `unsafe { lib.close() }` | Unloads the library, and uses up `lib` |

Opening a library needs `unsafe`, since it runs the library's code, which the checker never saw. So does `symbol`, which gives a pointer, and calling what `to_fn` makes of it, which is calling C: the program vouches that the function has the type it says. `close` needs `unsafe`, since a function found in the library would then call nothing. Dropping a `CLibrary` leaves the library loaded. A library opened twice is unloaded at the second `close`.

A `CLibrary` is a [handle](../reference/ownership.md#handles): it can't be copied, since it's closed once, by whatever holds it. It can go to another thread.

```calx
import std.c.{CLibrary}

fn main() {
    let lib = CLibrary.open("libfoo.so")!    // error: `open` is an `unsafe` function, so calling it needs `unsafe`
    _ = lib.copy()    // error: `CLibrary` can't be copied
    lib.close()    // error: `close` is an `unsafe` function, so calling it needs `unsafe`
}
```

## Where it looks

- **A path**, with a folder in it, such as `models/sherpa-onnx-c-api.dll` or `/opt/lib/libfoo.so`, is from the current folder, as a file's is.
- **A name** without a folder, such as `kernel32.dll` or `libc.so.6`, is found where the system finds libraries: the program's folder and the system's on Windows, and the system's library path elsewhere, as `ctypes` finds one. A file in the current folder is `./name`.
- **What the library needs**, the libraries it's linked against, are loaded from its own folder on Windows, then the system's, so a DLL shipped beside it is found, as onnxruntime.dll is beside sherpa-onnx-c-api.dll. Never from the current folder or `PATH`. On Linux and macOS they're found as the library was linked to find them, such as by an rpath of `$ORIGIN` or `@loader_path`.
- **Its symbols** are all resolved as it opens, so a library missing one fails then, not when it's called. On Linux and macOS they're kept to itself, so a library opened later doesn't use them in place of its own.

## Static libraries and iOS

A [static library](../reference/embedding.md) opens C libraries as a program does, on the host's thread or any other. On Linux, its host links `-ldl`, as the header made for it says.

iOS runs only code signed into the app, so an app can open a library it ships with, such as a framework in its bundle, and never one it downloaded. Opening one fails, and the error says so: `can't open PATH: ...; iOS opens only libraries signed into the app's bundle, so never one it downloaded`. A library an iOS app needs is linked into it instead.

## In C

`CLibrary` holds the system's handle: an `HMODULE` from `LoadLibraryExW` on Windows, with `LOAD_LIBRARY_SEARCH_DLL_LOAD_DIR` for a path, and `dlopen(path, RTLD_NOW | RTLD_LOCAL)` elsewhere. `symbol` is `GetProcAddress` or `dlsym`, and `close` is `FreeLibrary` or `dlclose`. They're in [runtime/calx_clib.c](../../runtime/calx_clib.c), which `Library.open` loads Calx libraries with too, and which is linked only into programs and static libraries that open one.
