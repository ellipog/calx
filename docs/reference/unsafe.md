---
title: Unsafe code and C functions
description: Code the compiler can't check - unsafe blocks, raw pointers and their methods - and declaring and calling C functions, and their C.
---

# Unsafe code and C functions

Calx is memory-safe outside `unsafe` (D23). Inside an `unsafe { }` block, code can use raw pointers and call C functions, which the compiler can't check. A program uses it to reach the operating system or a C library, and `std` uses it underneath safe functions such as [`std.io`](../std/io.md).

```calx
extern "C" fn abs(x: i32) -> i32

fn sum(xs: List<i32>) -> i32 {
    var total = 0
    unsafe {
        let p = xs.as_ptr()
        var i: usize = 0
        while i < xs.len() {
            total += p.add(i).read()
            i += 1
        }
    }
    return total
}

fn main() {
    let xs: List<i32> = [3, -4, 5]
    let n = unsafe { abs(sum(xs) - 10) }
    println("{n}")    // out: 6
}
```

## `unsafe` blocks

- `unsafe { }` is a block. Like any block, it can be a statement, or give a value: `let n = unsafe { abs(x) }`.
- Inside it, and only there, code can use pointers, call C functions and [`unsafe` functions](#unsafe-functions), call `set_len` on a list, and open and close a [library](libraries.md).
- A block that does none of these is an error, so every `unsafe` marks something unsafe. So is an `unsafe` inside another, which adds nothing.
- Its variables end with the block, as any block's do. A pointer can't leave it: the block's value can't be a pointer.

```calx
fn main() {
    unsafe {    // error: nothing in this block needs `unsafe`
        println("hi")
    }
}
```

## Safe-only builds (`--safe-only`)

`--safe-only` forbids `unsafe` blocks, `unsafe fn`, `unsafe impl`, `extern` declarations, raw pointer types (`*T`, `*const T`) and `extern "C" fn` / `unsafe fn` types outside `std` and explicitly blessed SDK ABI glue modules (CLX-620). Standalone plugin builds (`calx build --plugin`) enforce `--safe-only` by default (D15, D23).

```calx
// kind: safe-only
extern "C" fn abs(x: i32) -> i32    // error: `extern` isn't allowed in `--safe-only` builds

fn main() {
    let xs: List<i32> = [1, 2, 3]
    let n = unsafe { xs.as_ptr().read() }    // error: `unsafe` isn't allowed in `--safe-only` builds
    println("{n}")
}
```

- `std` modules are always allowed to use `unsafe` internally behind their safe APIs.
- SDK ABI glue modules can be blessed with `--allow-unsafe-module MOD` (matching `MOD` and `MOD.*`) or in the main package's `calx.toml` with `allow_unsafe_modules = ["sdk.abi"]` under `[package]`.
- A trusted plugin can opt in with `calx build --plugin --allow-unsafe`, which stamps `trusted_required = true` into the binary's `calx_plugin_info` descriptor so a host can inspect the binary before initializing it ([standalone plugins](embedding.md#standalone-plugins-plugin)).

## Sealed builds (`--sealed`)

Building a program can run its code and read files it names: an [`@attribute`](attributes.md) function runs in the compiler's place with all of `std`, [`embed`](variables.md#file-constants) puts any file the compiler can read in the program, and a calx.toml can have C compiled and git run. `--safe-only` stops none of that. `--sealed` does, so a server can build a plugin someone uploaded (CLX-968):

```sh
calx build --target wasm32 --release --sealed --trust-package vendor/sdk upload/plugin.calx -o plugin.wasm
```

Only `std` and the packages the command names with `--trust-package` are trusted. For everything else, each of these is an error, and it's found before any of the program runs:

- An `@attribute` function, whether it's used or not, and one an attribute wrote.
- `embed`, whether the file is there or not, and in the code an attribute wrote.
- What `--safe-only` forbids. The program's `allow_unsafe_modules` has no effect.
- A `[c]` table in calx.toml.
- A dependency from git, of a trusted package too: give it as a `path`.
- A dependency whose folder is outside the program's package, unless it's a trusted one or a trusted package's.
- A module, calx.toml or calx.lock that's a link to a file outside the packages the program uses.
- A `module` line that makes the source root a folder above the program's package.

The program's package is the folder of the nearest calx.toml at or above the main file, or the main file's own folder without one, so put uploaded source in a folder with a calx.toml, or in one with none above it.

`--trust-package DIR` goes by the folder a file is really in, not the names the program chooses. A program with its own `sdk/attrs.calx` isn't trusted as `sdk`, and one whose calx.toml points `sdk` at another folder gets that folder's rules. A trusted package's attributes run, so they have to be safe with any argument: one that opened a file its argument names would open it for the program. What they write has the rules of the module it's written into.

A sealed build doesn't ask git about the source, so [`std.build_info`](../std/build-info.md) has no commit or branch. `--allow-unsafe` and `--allow-unsafe-module` can't be given with it. A calx from before `--sealed` stops at the unknown option, so it never builds without these rules.

It's about the build. What the program does when it runs is up to what runs it: a `wasm32` module reaches only what its host gives it, and a native program or library reaches everything its user can. How long a build takes and how much memory it uses aren't limited either.

## `unsafe` functions

`unsafe fn` declares a function that only `unsafe` code can call. It's for a safe-looking function whose caller must know something the compiler can't check, or that reaches what safe Calx mustn't see, such as [the clock](../std/time.md).

```calx
extern "C" fn abs(x: i32) -> i32

/// Callers promise `x` isn't `i32.MIN`, whose magnitude doesn't fit.
unsafe fn magnitude(x: i32) -> i32 {
    return unsafe { abs(x) }
}

fn main() {
    let n = unsafe { magnitude(-5) }
    println("{n}")    // out: 5
}
```

Calling it outside `unsafe` is an error:

```calx
unsafe fn magnitude(x: i32) -> i32 {
    return x.abs()
}

fn main() {
    _ = magnitude(-1)    // error: `magnitude` is an `unsafe` function, so calling it needs `unsafe`
}
```

- The body isn't `unsafe` itself: anything unsafe in it still goes in an `unsafe` block, so each unsafe operation is marked where it happens.
- It can be a method or a static function in an `impl` block, and `pub` like any function.
- An interface's functions can't be `unsafe`, and neither can a function that implements one, since an interface's functions can be called from anywhere, including generic code. `main` can't be `unsafe` either.

## Pointers

`*T` points at a `T` that can be read and written, and `*const T` at one that can only be read. In C they're `T*` and `T const*`.

Pointers are only used inside `unsafe`:

- Any expression whose value is a pointer must be inside `unsafe`, so a variable that holds one is declared there too, with its type written as `*T` if needed.
- A struct's field can be a pointer (CLX-332), so a struct can hold what C gave it, such as a library's handle. The struct is used anywhere, as any struct is; reading the field, or making the struct, is inside `unsafe`. A pointer can't be in a list, an array, a tuple, an optional or an enum's variant, or be a generic parameter.
- A function's parameters and result can be pointers when it's a [C function](#c-functions), an [`unsafe fn`](#unsafe-functions) or an [`@export_c`](#calling-calx-from-c) function, since only `unsafe` code calls the first two, and C the third. A safe function's can't.
- A `*T` goes where a `*const T` is wanted, as `T*` does in C. The other way needs a `cast`.
- Pointers are `Copy`, and compare with `==` and `!=`. So does a struct that holds one, by address.

| Method | Gives |
| --- | --- |
| `p.read()` | The value `p` points at. `T` must be `Copy` |
| `p.write(v)` | Stores `v` where `p` points. `p` must be a `*T`, and `T` `Copy` |
| `p.read_at(i)` | Reads the `i`-th element (`p.add(i).read()`), `i` a `usize`, `T` `Copy` |
| `p.write_at(i, v)` | Writes `v` to the `i`-th element (`p.add(i).write(v)`), `p` a `*T`, `T` `Copy` |
| `p.copy_from(src, n)` | Copies `n` non-overlapping `T` elements from `src: *const T` to `p: *T` (`memcpy`), `T` `Copy` |
| `p.copy_overlapping(src, n)` | Copies `n` possibly overlapping `T` elements from `src: *const T` to `p: *T` (`memmove`), `T` `Copy` |
| `p.zero(n)` | Zero-fills `n` `T` elements starting at `p: *T` (`memset`), `T` `Copy` |
| `p.add(n)` | A pointer `n` elements further on, `n` a `usize` |
| `p.is_null()` | Whether `p` is null |
| `p.addr()` | `p`'s address, as a `usize` |
| `p.cast<U>()` | The same address as a pointer to a `U`, `*U` or `*const U` as `p` is, as C's `(U*)p` |
| `p.to_fn<F>()` | The same address as a C function, of the [`extern "C" fn` type](#c-function-values) `F`, for an address C gave, such as [`CLibrary.symbol`](#c-libraries-opened-while-running)'s |
| `p.to_box()` | Takes back the box `b.into_ptr()` gave, from a `*T` |

On pointers to integer types (`i8`..`i64`, `u8`..`u64`, `isize`, `usize`), raw atomic operations are also available inside `unsafe` (paired with [`std.memory`](../std/memory.md) fences):

| Method | Does |
| --- | --- |
| `p.atomic_load_relaxed()` / `atomic_load_acquire()` / `atomic_load_seq_cst()` | Atomic load of `*p` with relaxed, acquire or sequentially consistent ordering |
| `p.atomic_store_relaxed(v)` / `atomic_store_release(v)` / `atomic_store_seq_cst(v)` | Atomic store of `v` to `*p` (`*T`) with relaxed, release or sequentially consistent ordering |
| `p.atomic_exchange_acq_rel(v)` | Atomic store of `v` to `*p` (`*T`), returning the previous value |
| `p.atomic_cas_acq_rel(expected, desired) -> bool` | Strong compare-and-swap on `*p` (`*T`), returning whether the exchange succeeded |
| `p.atomic_cas_seen_acq_rel(expected, desired)` | The same, returning the value found, which is `expected` when it succeeded. A loop that tries again needs no load of its own. One that fails is an acquire load |
| `p.atomic_fetch_add_relaxed(v)` / `atomic_fetch_add_acq_rel(v)` | Atomic fetch-add on `*p` (`*T`), returning the previous value |
| `p.atomic_fetch_sub_relaxed(v)` / `atomic_fetch_sub_acq_rel(v)` | Atomic fetch-subtract, returning the previous value. Like `fetch_add`, it wraps |
| `p.atomic_fetch_or_acq_rel(v)` / `atomic_fetch_and_acq_rel(v)` | Atomic OR and AND of `*p` with `v`, returning the previous value |

A place can be read as another type than it was written as, through two pointers that `cast` gives: what's read is the bytes written last, in a release build too, where C on its own leaves it undefined. The address has to be aligned for the type.

`read` and `write` copy whole values, so they need `Copy` types: copying a value that owns memory would leave two owners of it.

`b.into_ptr()` on a [`Box<T>`](boxes.md) gives its value to C as a `*T`, which C keeps and hands back, and `p.to_box()` takes it back as the box it was, which frees it when it ends. It's how C holds a Calx value it can't read, such as the state of a [static library](embedding.md), as Rust's `Box::into_raw` and `Box::from_raw` do. Each pointer goes back once: a second `to_box` of one would free it twice.

```calx
struct Counter {
    n: i32
}

fn main() {
    unsafe {
        let p = Box(Counter { n: 41 }).into_ptr()
        var back = p.to_box()
        back.value.n += 1
        println("{back.value.n}")    // out: 42
    }
}
```

Pointers come from the values they point into:

| Method | Gives |
| --- | --- |
| `xs.as_ptr()` | A `*const T` to a list's first element |
| `xs.as_mut_ptr()` | A `*T` to a list's first element. Needs a variable declared with `var`, or a `mut` parameter |
| `s.as_ptr()` | A `*const u8` to a `String`'s or `str`'s first byte |

A list or string that owns no memory, such as a new one, gives a null pointer. An empty one can still have memory, as after `clear`, and an empty part of a text can point into the text, so ask for the length to know whether there's anything to read. It's aligned for the type of the elements, and may not be for a larger one. Don't write through what `as_ptr` gives: the elements of a list literal that nothing changes can be in memory that's only for reading. A pointer into a list is good until the list grows, shrinks or is freed; nothing checks that inside `unsafe`.

```calx
fn main() {
    let xs: List<u8> = [1, 2]
    _ = xs.as_ptr()    // error: this is a pointer, `*const u8`, which can only be used inside `unsafe`
}
```

### Pointers to places

`addr_of(x)` gives a `*const T` to a variable, or to a field, an element or a box's value of one, where it is, as C's `&x` does, and `addr_of(mut x)` gives a `*T`, which needs a place that can be changed, as `as_mut_ptr` does (CLX-717). It's a pointer to the place itself, not to a copy: a `mut` parameter's place, and a `mut self`'s, is the caller's value.

```calx
struct Point {
    x: i32
    y: i32
}

fn grow(p: mut Point) {
    unsafe {
        let y = addr_of(mut p.y)
        y.write(y.read() * 10)
    }
}

fn main() {
    var p = Point { x: 1, y: 2 }
    grow(mut p)
    println("{p.y}")    // out: 20
}
```

- The place is a variable, `self`, or a field of one, a tuple's field, an element of a list, an array or a deque, or a box's or a `Shared`'s value, at any depth. Anything else is a value of its own, which has no place to point at until it's in a variable.
- The address is good only while the place isn't moved or dropped: until its variable ends, gets another value or is moved away, or until the list, deque or box holding it grows, shrinks or is freed. Nothing checks that inside `unsafe`.
- The compiler takes a `mut` view to be the only way to its value while the function holding it runs (D48), and tells C so. A pointer taken through that view, in that function or one it passed the view to, is a way through it. One taken anywhere else, such as one kept in a struct's field from before, isn't: while a function holding a view of the place, or of what holds it, is still running, don't read or change the place through it. A pointer kept for later should point into a box's value or a list's elements, which a view of what holds the box or the list doesn't cover, though a view of that value or element does.
- A function that only looks at a list or text, as `f` does in `f(xs)`, `f(xs[a..b])` and `f(s.to_bytes())`, may be given the elements where they are. While it runs, don't change them through a pointer. The part in `f(xs[a..b])` is a copy when the function with that call makes a pointer with `as_mut_ptr`, `addr_of(mut ...)` or `to_ptr`, but the compiler doesn't see one made elsewhere.
- `addr_of` isn't reserved: a function of the program's own named `addr_of` comes first.

```calx
fn main() {
    let k = 1
    unsafe {
        _ = addr_of(mut k)    // error: `k` can't be changed; declare it with `var` to change it
        _ = addr_of(k + 1)    // error: `addr_of` takes a variable, or a field, element or box value of one
    }
}
```

### Null pointers and addresses

`null_ptr<T>()` is a `*T` that points nowhere, C's `NULL`, for a C function's optional `T*` (CLX-389). Without `<T>`, it points to what the pointer expected there points to, as in `strtod(text, null_ptr())`.

`addr.to_ptr<T>()` is a `*T` at the address `addr`, a `usize`, as C's `(T*)addr`, and `addr.to_fn<F>()` is the C function there, of the [`extern "C" fn` type](#c-function-values) `F`. They're `p.addr()` and `f.addr()` the other way, for an address worked out as a number, such as a library's base and an offset into it.

```calx
extern "C" {
    fn abs(x: i32) -> i32
    fn strtod(s: *const u8, end: **u8) -> f64
}

fn main() {
    let xs: List<u8> = [10, 20, 30]
    let text: List<u8> = [b'2', b'.', b'5', 0]
    let magnitude: extern "C" fn(i32) -> i32 = abs
    unsafe {
        let start = xs.as_ptr().addr()
        println("{(start + 2).to_ptr<u8>().read()}")    // out: 30
        println("{strtod(text.as_ptr(), null_ptr())}")    // out: 2.5
        let f = magnitude.addr().to_fn<extern "C" fn(i32) -> i32>()
        println("{f(-7)}")    // out: 7
    }
}
```

- Both need `unsafe`, `to_fn` too, though a C function's value can be used outside it: nothing checks that anything is at the address, or that a function there takes what `F` says.
- An address held in a `u64`, such as a base read from `/proc/self/maps`, converts with `usize.wrap(addr)`, which keeps it as it is on a 64-bit system. `usize` is 32 bits on `wasm32`, so no `u64` converts to one exactly.
- A pointer from `to_ptr` is a `*T`, which goes where a `*const T` is wanted.
- `null_ptr` isn't reserved: a function of the program's own named `null_ptr` comes first, and so does a `to_ptr` or `to_fn` from an interface a number implements.

```calx
fn main() {
    let base: u64 = 4096
    unsafe {
        _ = base.to_ptr<u8>()    // error: `to_ptr` takes an address as a `usize`, and this is a `u64`; convert it with `usize.wrap(...)`
        _ = null_ptr()    // error: can't tell what `null_ptr` points to here; give it, as in `null_ptr<u8>()`
    }
}
```

## Filling a list from C

`xs.set_len(n)` sets a list's length without making or dropping elements, for code that has written them through a pointer, such as a C function that reads into a buffer. It needs `unsafe`, since the elements up to `n` must have been written, and elements that are `Copy`. A length past the capacity panics. Set the length before anything that can grow the list, such as `reserve` or `push`: growing keeps only the elements up to the length, so it copies what the list holds rather than all the room it had.

```calx
fn fill(xs: mut List<u8>, n: usize, byte: u8) {
    xs.reserve(n)
    unsafe {
        let start = xs.len()
        let p = xs.as_mut_ptr().add(start)
        var i: usize = 0
        while i < n {
            p.add(i).write(byte)
            i += 1
        }
        xs.set_len(start + n)
    }
}

fn main() {
    var xs: List<u8> = [1]
    fill(mut xs, 2, 7)
    println("{xs}")    // out: [1, 7, 7]
}
```

## C functions

`extern "C" fn name(params) -> T` declares a function written in C. An `extern "C" { }` block declares several.

```calx
extern "C" {
    fn memcmp(a: *const u8, b: *const u8, n: usize) -> i32
    fn memset(to: *u8, byte: i32, n: usize) -> *u8
}

fn main() {
    var xs: List<u8> = [0, 0, 0]
    let ys: List<u8> = [9, 9, 0]
    unsafe {
        _ = memset(xs.as_mut_ptr(), 9, 2)
        println("{memcmp(xs.as_ptr(), ys.as_ptr(), 3)}")    // out: 0
    }
}
```

- The function's name is its C name, unless [`@link_name`](#another-name-or-other-types) gives another.
- It has no body, and can't be generic.
- Its parameters and result are C types: integers, floats, `bool`, [C function types](#c-function-values), and pointers to those or to an [`@repr(c)` struct](#structs-c-reads). It can return nothing.
- Its parameters are plain values, so they can't be `mut` or `own`. Pass a pointer instead.
- Calling it needs `unsafe`.
- Like any function, it's private to its module unless `pub`, and one that's never used is an error.
- [`@assume`](contracts.md#c-functions) says what it does, such as that it never allocates, for a function held to a [contract](contracts.md) that calls it. Nothing checks that.
- A C function has one signature. Two modules can both declare it, but the same way, or it's an error, unless one is marked [`@link_name`](#another-name-or-other-types).

The only foreign ABI is `"C"`.

### Structs C reads

`@repr(c)` lays a struct out as C lays out one with the same fields: in the order they're written, each at the next multiple of its alignment. Other structs' fields are put in the order that wastes the least room, which C can't know. C gets a pointer to one:

```calx
import std.memory.{uninit}

/// C's `struct tm`, as far as every system has it.
@repr(c, "tm")
struct Calendar {
    sec: i32
    min: i32
    hour: i32
    mday: i32
    mon: i32
    year: i32
    wday: i32
    yday: i32
    isdst: i32
    room: [i64; 4]    // what some systems keep after it
}

extern "C" fn mktime(t: *Calendar) -> i64

fn main() {
    var t = unsafe { uninit<Calendar>() }
    t.sec = 0
    t.min = 0
    t.hour = 12
    t.mday = 32    // the 32nd of January
    t.mon = 0
    t.year = 126
    t.isdst = -1
    _ = unsafe { mktime(addr_of(mut t)) }
    println("{t.mon + 1}/{t.mday}")    // out: 2/1
}
```

- Its fields are what C has: integers, floats, `bool`, pointers, `extern "C" fn`s, other `@repr(c)` structs, and arrays `[T; N]` of any of those but pointers, which [no other type holds](#pointers): write a field for each. An enum isn't, since C can put a number in it that no variant has: hold the number, and read it with [`try_from`](enums.md#representations). `@repr(c)` on the enum gives C [names for its numbers](embedding.md#enums).
- A C function or an `@export_c` one takes a pointer to it, not the struct itself.
- It's an ordinary struct otherwise. It isn't generic, and it has at least one field.
- C's compiler leaves gaps so that each field is aligned, and what's in a gap is never set. Order the fields from the largest to the smallest, or name the gap as a field, such as `reserved: u32`, if the bytes are compared or sent somewhere.
- A library's [header](embedding.md#structs) declares it, by its own name or the one given: `@repr(c, "app_config")`.
- [`std.c`](../std/c.md#cs-types) has C's names for the types, such as `c.int` and `c.size_t`, for fields copied from a C header.

A pointer field can have a null default, `null_ptr()`, and `uninit<T>()` from [`std.memory`](../std/memory.md) makes a struct for C to fill in. C's arrays are a pointer and a count, which `as_ptr()` and `len()` of a list or an array give. A pointer can go through [`cast`](#pointers), as here, where each struct in a chain starts with the same two fields:

```calx
@repr(c)
struct Base {
    kind: i32
    next: *const Base
}

@repr(c)
struct Point {
    x: f32
    y: f32
}

@repr(c)
struct Outline {
    kind: i32 = 1
    next: *const Base = null_ptr()
    points: *const Point = null_ptr()
    count: u32 = 0
}

@repr(c)
struct Name {
    kind: i32 = 2
    next: *const Base = null_ptr()
    letters: [u8; 4]
}

fn main() {
    let points = [Point { x: 0.0, y: 1.0 }, Point { x: 2.0, y: 3.0 }]
    let name = Name { letters: [97, 98, 99, 0] }
    unsafe {
        let outline = Outline {
            next: addr_of(name).cast<Base>(),
            points: points.as_ptr(),
            count: u32.wrap(points.len()),
        }
        println("{outline.next.read().kind} {outline.points.read_at(1).y}")    // out: 2 3.0
    }
}
```

### Unions

`@repr(c_union)` makes a struct a C union: its fields all start at the same place, it's as large as the largest of them, and it's aligned as the most aligned one is. A struct that holds one is laid out around it as C lays it out.

```calx
@repr(c_union)
struct Number {
    whole: i64
    part: f64
}

@repr(c)
struct Value {
    kind: u8
    of: Number
}

fn text(v: Value) -> String {
    unsafe {
        return if v.kind == 0 { "{v.of.whole}" } else { "{v.of.part}" }
    }
}

fn main() {
    println(text(Value { kind: 0, of: Number { whole: 7 } }))    // out: 7
    println(text(Value { kind: 1, of: Number { part: 0.5 } }))    // out: 0.5
}
```

- A literal gives one field, and its fields have no defaults. What the other fields' bytes hold past that one isn't set.
- Using a field needs `unsafe`, since nothing says which one the union holds. Reading another reads the same bytes as that field's type.
- It can't be compared, shown, hashed or taken apart by a pattern, and neither can a struct that holds one, unless the struct [writes its own](comparing.md#writing-your-own).
- Its name in C can be given: `@repr(c_union, "app_number")`.
- The rest is as for an `@repr(c)` struct: the same field types, and C takes a pointer to it.

```calx
@repr(c_union)
struct Number {
    whole: i64
    part: f64
}

extern "C" fn take(n: Number)    // error: `Number` isn't a C type; a C function takes integers, floats, `bool`, pointers and `extern "C" fn` types; pass a pointer to it

fn main() {
    let n = Number { whole: 1 }
    println("{n.whole}")    // error: `whole` is a field of `Number`, a C union, which can hold another of its fields, so using it needs `unsafe`
    unsafe { take(n) }
}
```

### Another name or other types

`@link_name("memmove")` on a C function calls the C function of that name, under the declaration's own name and with its own types, which needn't match another declaration's (CLX-737). So a module can call `memmove` with integer addresses, though std.io declares it with pointers:

```calx
extern "C" {
    @link_name("memmove") fn move_at(to: usize, from: usize, n: usize) -> usize
}

fn main() {
    var xs: List<u8> = [1, 2, 3, 4]
    unsafe {
        let at = xs.as_mut_ptr().addr()
        _ = move_at(at + 2, at, 2)
    }
    println("{xs}")    // out: [1, 2, 1, 2]
}
```

- The name can be the C function's own, as in `@link_name("memmove") fn memmove(...)`.
- The types must still match what the C function takes and gives at the machine level: an integer in place of a pointer is right only where they're the same size, as `usize` always is and `u64` isn't on `wasm32`.
- A call to it goes through the C function's address, so clang can't apply what it knows of the function under its other declaration, such as that `memmove` writes only through its pointer parameters, which integer addresses aren't.
- The name is letters, digits and `_`, and can't start with `cx_` or `calx_`, which are the runtime's.
- A plain declaration that differs from another module's is still an error, which says to add `@link_name`, since one of the two is usually wrong.

### Linking a C library

A function from the C library and the system's own libraries links as it is. One from another library, such as libmpv, needs `@link` on its `extern` block or on the function, naming the library as the linker's `-l` does: `@link("mpv")` links `libmpv.so` on Linux, `libmpv.dylib` on macOS, and `mpv.lib` or `libmpv.dll.a`, the import library for `mpv.dll`, on Windows (CLX-331). A static library, `libmpv.a`, links the same way.

```calx
@link("m", os: "linux")
extern "C" {
    fn sqrt(x: f64) -> f64
}

fn main() {
    println("{unsafe { sqrt(2.25) } == 1.5}")    // out: true
}
```

- `@link("name", os: "windows")` links it only for that system: `"windows"`, `"linux"`, `"macos"` or `"ios"`. Several `@link`s on one block can each name a system, for a library whose name differs on each.
- `@link(framework: "Cocoa")` links a macOS or iOS framework, and is left out on the other systems.
- A library is linked only when the program calls a function under its `@link`, so a module that wraps one costs nothing to a program that doesn't use it.
- [`calx build -l mpv`](command.md#options) links one without an attribute, and `-L FOLDER` adds a folder the linker looks in, for a library that isn't where the system keeps its own: `calx run -L vendor/mpv app.calx`.
- A package lists the libraries it links, and the C and C++ it compiles, under [`[c]` in its calx.toml](../guide/packages.md#c-and-c-in-a-package), for every system or each one (CLX-371).

A program that links a shared library finds it as it starts in the folders the system looks in, and beside the program itself, on every system, as Windows finds a DLL; on macOS, one whose install name starts with `@rpath/`, as `-install_name @rpath/libmpv.dylib` gives it. So a program built with `calx build -o dist/app` runs with `libmpv.so`, `libmpv.dylib` or `mpv.dll` copied into `dist`. `calx run`, `calx test` and `calx eval` start it from the build cache, so they also have it look in the `-L` folders. A [static library](embedding.md) doesn't link them itself; the program that links it does.

## C function values

`extern "C" fn(params) -> T` is the type of a C function's address, C's `T (*)(params)` (CLX-333). Its parameters and result are C types, as a C function's are. A value of it is a C function, which a C function takes to call back, such as `qsort`'s comparison; an [`@export_c`](#calling-calx-from-c) function, which C can call; or an address C gave, with `p.to_fn<F>()`, or a [number](#null-pointers-and-addresses), with `addr.to_fn<F>()`. Calling one is calling C, so it needs `unsafe`.

For an `extern "C" fn` value `f`, `unsafe { f.addr() }` gives its address as a `usize` (CLX-632), which `addr.to_fn<F>()` turns back into one. For an `@export_c` function this is the C entry point, not the Calx function. An ordinary Calx `fn` has no `addr`. Keep the library loaded while using an address from it, and call through exactly the original signature.

```calx
extern "C" {
    fn qsort(base: *u8, n: usize, size: usize, cmp: extern "C" fn(*const u8, *const u8) -> i32)
    fn abs(x: i32) -> i32
}

@export_c
fn by_byte(a: *const u8, b: *const u8) -> i32 {
    return unsafe { i32(a.read()) - i32(b.read()) }
}

fn main() {
    var xs: List<u8> = [9, 3, 7, 1]
    unsafe {
        qsort(xs.as_mut_ptr(), xs.len(), 1, by_byte)
    }
    println("{xs}")    // out: [1, 3, 7, 9]
    let magnitude: extern "C" fn(i32) -> i32 = abs
    println("{unsafe { magnitude(-6) }}")    // out: 6
}
```

A Calx function or a closure isn't one. C calls the address with nothing else, so a closure's captures would be lost, and a Calx function's errors and parameter modes aren't C's. What a callback needs goes through a pointer C hands back to it, as with C's own `void* user_data`:

```calx
fn twice(x: i32) -> i32 {
    return x * 2
}

fn main() {
    let f: extern "C" fn(i32) -> i32 = twice    // error: `twice` is a Calx function, and an `extern "C" fn(i32) -> i32` is a C one; mark `twice` `@export_c`, so C can call it
    _ = f
}
```

### C libraries opened while running

A C library the program finds only when it runs, such as one it downloaded, is opened with [std.c](../std/c.md)'s `CLibrary`, as Python's `ctypes.CDLL` opens one, and `symbol` gives the address of a function in it, which `to_fn` makes one Calx calls (CLX-477). It works the same on Windows, Linux and macOS, in a program and in a [static library](embedding.md), so a module needn't declare `LoadLibraryW` or `dlopen` itself, which no one module could do for every system: the link would fail on the systems without the one it declared.

```calx
import std.c.{CLibrary}
import std.env.{os}

fn main() {
    let name = if os() == "windows" { "ucrtbase.dll" } else if os() == "macos" { "libSystem.dylib" } else { "libc.so.6" }
    let libc = unsafe { CLibrary.open(name)! }
    let abs = unsafe { libc.symbol("abs").to_fn<extern "C" fn(i32) -> i32>() }
    println("{unsafe { abs(-7) }}")    // out: 7
    unsafe { libc.close() }
}
```

## Calling Calx from C

`@export_c` makes a function C can call, by its own name or the one the attribute gives: `@export_c("mylib_open")` (CLX-333). Its address is an [`extern "C" fn`](#c-function-values) value, and a [static library](embedding.md) exports it, in the C header made for it.

```calx
@export_c("lib_add")
fn add(a: i32, b: i32) -> i32 {
    return a + b
}

fn main() {
    let f: extern "C" fn(i32, i32) -> i32 = add
    println("{unsafe { f(2, 3) }}")    // out: 5
}
```

- Its parameters and result are C types, plain values, as a C function's are. Text and lists go as a pointer and a length.
- It can't fail, be generic, be `unsafe`, be `@track_caller` or `@export`, or never return.
- A panic in it ends the process in a program, as any panic does. In a [static library](embedding.md#panics) it doesn't: the call returns to C, and the host hears why (CLX-407). It returns its result type's zero then, `0`, `false` or a null pointer, or what `on_panic:` gives, a constant of its result type, an integer or a `bool`: `@export_c(on_panic: -1)`, or `@export_c("lib_send", on_panic: -1)` with a name.
- Its C name is a C identifier, not a word of C's such as `int` or a type of its headers' such as `size_t`, not one starting with `cx_` or `calx_`, which are the runtime's, and no other function's.
- The function itself is still a Calx function, which Calx code calls as any other.

```calx
// kind: staticlib
@export_c(on_panic: "no")    // error: expected `i32`, found `str`
fn lib_div(a: i32, b: i32) -> i32 {
    return a / b
}

@export_c(on_panic: 300)    // error: 300 doesn't fit in `u8` (0 to 255)
fn lib_level() -> u8 {
    return 1
}

@export_c(on_panic: -1)    // error: `on_panic` is what the function gives back when it panics, and this one gives back nothing
fn lib_reset() {}

@export_c(on_panic: 1.0)    // error: `on_panic` is for a function that gives back an integer or a `bool`; one that gives back an `f64` gives its zero when it panics
fn lib_ratio() -> f64 {
    return 0.5
}
```

### Callbacks on C's threads

In a native program, `@export_c(host: true)` or `@export_c("log_line", host: true)` makes a [host callback](../std/plugin.md#host-callbacks) that allocates in the program's heap when called by a bound plugin.

C can call an `@export_c` function on any thread: one Calx started, the host's own, or a C library's, such as an audio callback. What the runtime keeps for each thread, its allocator's heap and the errors std's calls leave, is made the first time a thread needs it, so a thread Calx didn't start runs Calx as one it did, and output from it takes the same lock as everyone's. What's for the whole process is set up once, by `main` in a program and by `calx_init` in a static library, or as it's loaded in one with an [`@on_load`](embedding.md#starting-as-the-library-loads) function. A call before that, or after `calx_shutdown`, is refused: the runtime says which function C called and ends the process with status 101, rather than run Calx with nothing set up.

```text
calx: C called `core_start` before `calx_init`, so the runtime hasn't started; call `calx_init` first
```

The values a callback gets are C's, so nothing of Calx's is shared by it, except what a pointer it was handed points at. Code that gives a thread such a pointer vouches for what it points at: a struct whose fields hold pointers isn't [`Send`](parallel.md) until it says so with `unsafe impl Send for S {}`, which says the pointers may be used on another thread, as Rust's `unsafe impl Send` does. It's in the struct's own module, and has no body.

```calx
import std.thread.{Task}

struct Sink {
    on_event: extern "C" fn(i32)
}

unsafe impl Send for Sink {}

struct Worker {
    sink: Sink
}

impl Task for Worker {
    fn run(own self) {
        unsafe { (self.sink.on_event)(7) }
    }
}

@export_c
fn heard(n: i32) {
    println("heard {n}")
}

fn main() {
    let worker = Worker { sink: Sink { on_event: heard } }
    unsafe { Thread.spawn(worker).join() }    // out: heard 7
}
```

A generic struct says it for every type it takes, and only when those are `Send` too: `unsafe impl<T: Send> Send for Ring<T> {}`. So a `Ring<i32>` can go to another thread, and a `Ring` of something that can't, can't either. The `impl` gives each type parameter the bound `Send` and the bounds the struct itself has, and no others, and can't be for one set of types, such as `Ring<i32>`.

A callback that C calls without a pointer of the caller's, as a C library's callback without user data, finds what it keeps between calls in std.memory's [`Global`](../std/memory.md#global): one value of a type for the whole process, which a call takes and puts back, and which a call on another thread waits for meanwhile (CLX-738).

## Owning what C gave

A [`@handle`](ownership.md#handles) struct can have a `drop`, `fn drop(mut self)`, which runs once wherever the value ends: at the end of its scope, when its variable gets another value, when a list holding it is freed, or in the function it moved to (CLX-332). So a safe wrapper owns what a C library gave, such as `mpv_create`'s handle, and gives it back, as Rust's `Drop` does:

```calx
extern "C" {
    fn malloc(n: usize) -> *u8
    fn free(p: *u8)
}

@handle
struct Buffer {
    p: *u8
    name: String
}

impl Buffer {
    fn new(name: own String) -> Buffer {
        return unsafe { Buffer { p: malloc(16), name: name } }
    }

    fn drop(mut self) {
        println("freeing {self.name}")
        unsafe { free(self.p) }
    }
}

fn main() {
    var b = Buffer.new("first")
    b = Buffer.new("second")    // out: freeing first
    println("using {b.name}")    // out: using second
}
// out: freeing second
```

- Only a `@handle` struct has one, since a value that could be copied would be dropped once for each copy. It's never called by hand: to end a value early, pass it to a function that takes it with `own`.
- A value moved away isn't dropped where it was, and one whose fields are all zero, such as one that never got a handle, isn't dropped at all.
- A pattern can't take a struct with a `drop` apart, since `drop` runs on the whole value. Read its fields instead.
- A generic struct's is in an `impl` for every type it takes, with the bounds the struct has and no others, since every value is dropped the same way. Each set of types gets its own copy of the function, made when a value of those types is, though nothing calls it by name. A `drop` can make handles of other types, but not of a bigger type of its own struct each time, which would never end.

```calx
@handle
struct Lease<T: Display> {
    id: i32
    of: T
}

impl<T: Display> Lease<T> {
    fn drop(mut self) {
        println("lease {self.id} of {self.of} is over")
    }
}

fn main() {
    let a = Lease { id: 1, of: "a room" }
    let b = Lease { id: 2, of: 12.5 }
    println("{a.id + b.id}")    // out: 3
}
// out: lease 2 of 12.5 is over
// out: lease 1 of a room is over
```

## In C

- A pointer is `T*` or `T const*`, and its methods are plain C: `*p`, `*p = v`, `p + n`, `p == 0`, `(U*)p`. `null_ptr<T>()` is `(T*)0`, and `addr.to_ptr<T>()` is `(T*)addr`.
- A C function is declared in each C file that calls it, under the name `cx_c_name`, with an asm label giving the linker its real name: `extern cx_i32 cx_c_abs(cx_i32) __asm__(CX_SYMBOL("abs"));`. So a declaration never meets one a header makes, and two declarations of the same function, which must agree, are the same C.
- An `extern "C" fn` type is a C function pointer, and calling one is `f(x)`.
- An `@export_c` function is its Calx function, called by a small C function under the C name, which checks that the runtime has started and calls it. In a static library that C function passes its arguments in a struct to `cx_staticlib_call`, which calls the Calx function from a place a panic comes back to, and returns `on_panic`'s value if it does.
- `unsafe` adds nothing to the C. It's a promise checked by the reader, not by the program.
