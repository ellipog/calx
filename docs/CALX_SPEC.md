---
title: Calx spec
description: The design of every Calx feature that isn't built yet - types, memory, strings, collections, actors and parallel loops, modules, C functions and attributes.
---

# Calx spec v0

This is the design of the Calx features that aren't built yet. What's built is in the [reference](README.md#reference), which is the normative text for it: when a feature ships, its section here moves to a reference page, and a link is left behind (D40). Each feature lives in exactly one place. The [roadmap](roadmap.md) sums up what's still here.

The design was first written for Calx's first large program, [Calcite](https://github.com/ellipog/calcite), a Minecraft server with plugins, from its [sketches](https://github.com/ellipog/calcite/blob/main/docs/sketches/README.md) and five [sample plugins](https://github.com/ellipog/calcite/blob/main/plugins/samples/README.md), so many of the examples are about a game world. Each section settles the requirements that Calcite's build plan and [decision log](https://github.com/ellipog/calcite/blob/main/docs/decisions.md) set for it, and a [checklist](#must-checklist) at the end says where.

The examples use the syntax as it stands now. Unlike the reference's, they aren't compiled yet, since the features they use aren't built. Each is compiled from when its section moves to the reference (D41).

## Goals

In order:

1. **Exact where it matters.** Integer and float results are defined to the bit on every platform, and the Java-compatible types match Java's results, hash codes and orders, so code ported from Java can give the same answers. Calcite needs this to match the official server.
2. **Fast to run, and fast to build.** It compiles to C with no garbage collector and no hidden costs, and runs the [tick-loop benchmark](benchmarks.md) faster than Rust, which is the target, not just a tie (D89). Unlike Rust, building is quick too: a change rebuilds only what it touched, and `calx run` starts in moments ([Build speed](#build-speed)). When the two conflict, run time wins in release builds and build time wins in debug builds.
3. **Safe and strict by default.** No undefined behavior outside `unsafe`, so an untrusted plugin can't corrupt the program that loads it (D23). The type checker is stricter than Rust's ([Strictness](#strictness)).
4. **Simple to write.** No lifetimes, no locks, no null. Errors are values. The compiler checks that parallel work stays apart ([region scoping](#region-scoping)).

## Syntax overview

The basics the rest of this spec uses:

```calx
module example.basics

import std.collections.List

/// Doc comments start with three slashes, and the reference docs are built from them.
pub struct Point {
    x: i32
    y: i32 = 0                    // a field default
}

pub fn manhattan(a: Point, b: Point) -> i32 {
    let dx = (a.x - b.x).abs()   // let: immutable
    var dy = a.y - b.y           // var: mutable
    if dy < 0 {
        dy = -dy
    }
    return dx + dy
}
```

- Statements end at the end of the line. A line that ends in an operator or an open bracket continues on the next.
- Blocks use braces. `if`, `match` and blocks are expressions: `let x = if c { 1 } else { 2 }`.
- Comments are `//`. Doc comments are `///` and are required on every `pub` item of the Calcite host API (D41).
- A first line that starts with `#!` is skipped, so a file runs as a script, and `calx file.calx args` runs one as `calx run` does. Built: [running a file](reference/command.md#running-a-file)
- A UTF-8 byte order mark at the start of a file is skipped, and `calx fmt` keeps it (CLX-206). Built: [syntax](reference/syntax.md)
- `pub` makes an item visible outside its module. Everything else is private to the module.
- Attributes are `@name` or `@name(args)` before a declaration ([codegen hooks](#codegen-hooks)).
- Strings interpolate with `{expr}`: `"moved {d} blocks"`. A raw string, `#"..."#`, has no escapes and interpolates with `#{expr}`, and one that ends its line is a block. Built: [raw strings](reference/syntax.md#raw-strings) (D125)
- Loops are `while cond { }`, `while let pattern = value { }`, `for x in iterable { }` and `loop { }`, with `break` and `continue`. Built: [control flow](reference/control-flow.md#while-let) (D111). A `for` loop counts with `xs.enumerate()`, goes backwards with `rev()`, beside another list with `xs.zip(ys)` and in steps with `(a..b).step_by(n)`, all written into the loop itself, and goes over any type that implements the built-in `Iterator<T>`: [counting and stepping](reference/control-flow.md#counting-backwards-side-by-side-in-steps), [iterators](reference/control-flow.md#iterators) (CLX-101)
- Logic uses words: `and`, `or`, `not`. Comparison and arithmetic use the usual symbols.
- `match v { Pattern => expr, ... }` matches enum variants, `none` and `some(x)`, `ok(v)` and `err(e)`, literals, tuples and `_`.
- A function with no `->` returns nothing. `fn f() ! E` returns nothing but can fail with an `E`.
- Calls can name their arguments, `teleport(to: home)`, and parameters can have defaults, `fn f(n: i32 = 3)`. Built: [default values](reference/functions.md#default-values) (CLX-111)
- `b'0'` is a byte literal, the `u8` 48. Built: [byte literals](reference/syntax.md#byte-literals) (CLX-111)
- A closure passed as the last argument can follow the call: `p.after(ticks: 60) |p| { ... }`. Built: [after the call](reference/closures.md#after-the-call) (CLX-98)
- In an `impl T` block, a function whose first parameter is a `T` in any mode (`self: T`, `r: mut T`, `x: own T`) is a method, called as `value.f(...)`. `self` alone means a read-only `self: T`.

## Types

### Primitive types

Built: see [Types](reference/types.md).

### Compound types

Built: [Structs](reference/structs.md), [Enums](reference/enums.md), [Tuples](reference/tuples.md), fixed arrays ([Types](reference/types.md#arrays)), [Lists](reference/lists.md), plain functions as values, `fn(A, mut B) -> R ! E` ([functions as values](reference/functions.md#functions-as-values), D122), and [closures](reference/closures.md), `|a| expr`, each with a type of its own, passed to parameters with bounds such as `Fn(A) -> B` and reading what they capture where it is, or changing it where the bound is `FnMut(A) -> B` (CLX-161), or plain `fn(A) -> B` values when they capture nothing (CLX-98). Still to build:

- **Wrapper structs:** `struct Name(String)` holds one field, read as `.0`.

### Optionals, no null

Built: see [Optionals](reference/optionals.md) and [Patterns](reference/patterns.md), and `opt.map(|x| ...)` ([closures](reference/closures.md#methods-that-take-one)). Still to build:

- `opt.or(default)`, as a method beside `??`.
- `?.` calling a method that changes the value, `opt?.push(x)`, where it is. Methods that look at it or take it are built (CLX-282).
- Binding names in or-patterns, `Circle(r) | Ring(r)`, when every alternative binds the same names with the same types.

### Errors are values

Built: see [Errors](reference/errors.md). `-> T ! E` and `fn f() ! E`, `fail e`, `try f()`, matching `ok(v)` and `err(e)` with `match`, `if let` and `let ... else`, `f()!`, and `fn main() ! E`, which shows the error and exits with status 1. A result is handled at the call, so it's never stored or dropped (D91). `try` converts the call's error to the function's through the built-in `From<T>` when their types differ ([converting errors](reference/errors.md#converting-errors), D103), and into the built-in [`Error`](reference/errors.md#error) from any error that can be shown, with `.context(...)` to say what was being done (CLX-95). Still to build:

- `! E` in closures' types.

### Interfaces and generics

Built: see [Generics](reference/generics.md) and [Interfaces](reference/interfaces.md), including [generic interfaces](reference/interfaces.md#generic-interfaces) such as `From<T>`, implemented once for each list of arguments, with calls that choose between the impls by their types (D103), and [operators](reference/interfaces.md#operators) from `Add<T>`, `Sub<T>`, `Mul<T>`, `Div<T>`, `Rem<T>` and `Neg`. Their operands are views, so a type that owns memory, such as a big integer, can have them as a value type can, and numbers satisfy them in generic code (CLX-143). The rest came in CLX-72:

- [`dyn Shape`](reference/interfaces.md#holding-any-type-dyn), an owned value of any type implementing `Shape`, called through a table. A value becomes one where one is wanted, and for an argument that's only looked at, it's a view of the value where it is.
- [Associated types](reference/interfaces.md#associated-types), `type Item` in an interface, which `C.Item` names.
- Generic functions and constants' defaults in interfaces ([declaring one](reference/interfaces.md#declaring-one)).
- [`Index` and `SetIndex`](reference/interfaces.md#indexing), for `a[k]` on a type of one's own.

[Length parameters](reference/generics.md#lengths), `fn f<const N: usize>(xs: [T; N])`, give a function arrays of any length, one copy per length, as Rust's const generics do for lengths (CLX-323). Structs, enums, impls and interfaces' functions have them too, as `struct Grid<const W: usize>`, written `Grid<8>`, and a call can give them with the types, `zeros<i32, 8>()` (CLX-324). An interface itself can't have one.

### Derived properties

The compiler works these out for each type, without being asked:

| Property | Holds when |
| --- | --- |
| `Copy` | Every field is `Copy` and the type owns no heap memory. Copying is implicit only for these |
| `Equal`, `Display`, `Hash`, `Order` | Every field has them. A struct or an enum can write its own instead |
| `JavaHash` | Java's `hashCode`: built into numbers, `bool`, `char`, `rune`, text and lists. A struct or an enum has the one it writes, as a Java class does |
| `Send` | The value can cross between regions: no views, no closures that capture views, nothing that's only valid in one place. Plain data and handles are `Send` |
| `Share` | Deeply immutable while shared, so many parallel iterations can read it at once |

Built: `Copy` ([Types](reference/types.md)), `Equal`, `Order` and `Display` ([Comparing and printing](reference/comparing.md)), and `Hash` ([Maps and sets](reference/maps.md#hash)), with their bounds, which generic code compares, orders, prints and hashes through. `Order` gives `<`, `cmp` and [sorting](reference/lists.md#sorting). A struct or an enum can [write its own](reference/comparing.md#writing-your-own) `Equal`, `Display`, `Hash` or `Order` by implementing the built-in interface of that name (D102): to compare only some fields, to show a block position as `1, 64, -3`, or to keep a field out of logs. What holds it uses it too, a type with its own `Equal` writes its own `Hash` to be a key, and one with its own `Order` is sorted stably. [`JavaHash`](reference/java-maps.md#javahash) is the key of a `JavaHashMap` (D105). Still to build:

- **`Share`**, with shared values. `Send` is built: every type is `Send` except one that is or holds a pointer or an arena list, and a generic parameter is `Send` when it has the bound ([std.mail](std/mail.md#items)).

### Handles

`Handle<T>` is a generational reference into a slot map: a 32-bit index and a 32-bit generation. Using one gives `T?`-like access:

- `if let v = map.find(h)` finds nothing if the object died or moved away, and `map.get(h)` copies a `Copy` value out or gives `none`.
- `map[h]` panics in that case. Calcite core uses this where a stale handle would be a bug.

Built: [Slot maps](reference/slot-maps.md) (CLX-69).

Handles are `Copy` and `Send`, which makes them the way to refer to an entity, player or chunk from anything that outlives one handler. Calcite's `PlayerRef` and `EntityRef` wrap handles with a UUID, so they still mean the same object after a region handoff.

## Integer and float semantics

Calx matches Java exactly. It's all built, and in the reference: [Integers](reference/integers.md), [Floats](reference/floats.md) and [Conversions](reference/conversions.md). That includes `x.mul_add(a, b)`, Java's `Math.fma`; `i64.round(d)` and `i32.round(f)`, Java's `Math.round`; and `x.rint()`, Java's `Math.rint`. `"{x}"` gives exactly what Java's `Double.toString` and `Float.toString` give, for SNBT and JSON, so there's no separate `java_string` method.

### Transcendental functions

- `sqrt`, `abs`, `floor`, `ceil`, `rint` and `mul_add` are methods on the float types. They're exact in IEEE, so every implementation agrees.
- Built: `sin`, `cos`, `tan`, `asin`, `acos`, `atan`, `atan2`, `exp`, `expm1`, `log`, `log10`, `log1p`, `pow`, `cbrt`, `hypot`, `sinh`, `cosh` and `tanh`, in two modules with the same names (D97):
  - [`std.java.math`](std/java-math.md) gives Java's `StrictMath` results bit for bit on every platform, for code that must compute what vanilla computes. It's ported from fdlibm, the library `StrictMath` is defined by, with fdlibm's license notice kept (D59, D60). Porting is the surest way to get the same constants and order of operations, which decide the last bit. It matched JDK 25 on 1,043,282 arguments, and the rig checks every function against `StrictMath`.
  - [`std.math`](std/math.md) is fast, within about half an ULP, and also the same on every platform, since it's all Calx. Its `exp`, `log`, `pow`, `sin`, `cos` and `tan` are its own, faster than glibc and the Windows CRT and more accurate than fdlibm: `exp`, `log` and `pow` are table-driven, and `sin`, `cos` and `tan` share one kernel with no branch on the quadrant. The rest call `std.java.math` until faster algorithms replace them.
- Vanilla calls `Math`, not `StrictMath`: `sqrt` 102 times, `pow` 70, `sin` 30, `cos` 23, `log` 9, `atan2` 9, `acos` 5, `asin` 2, and `log1p` and `hypot` once each. `Mth`'s sine table is filled with `Math.sin` at startup, and every `nextGaussian()` goes through `Math.log`.
- On x86-64, HotSpot replaces some of these with its own intrinsics. The rig measured how far they drift from `StrictMath` on JDK 25.0.5 (`P1.5`, 500,000 arguments per input range):

  | Function | Results that differ from `StrictMath` | Worst |
  | --- | --- | --- |
  | `sin`, `cos`, `tan` | 1.7-3.7% | 1 ULP |
  | `pow` | 8.8-9.8% on ordinary inputs | 1 ULP |
  | `log` | 7.2% on (0, 1), 0.9% on [1, 10^6) | 1 ULP |
  | `exp` | 9.4% | 1 ULP |
  | `log10` | 1.7% | 1 ULP |
  | `cbrt` | 8.3% | 1 ULP |
  | `tanh` | 0.7-2.8% | 2 ULP |
  | `asin`, `acos`, `atan`, `atan2`, `hypot`, `log1p`, `expm1`, `sinh`, `cosh`, `sqrt` | none | |

  `Mth`'s sine table is the same either way, since rounding to `f32` hides the difference.
- Matching the intrinsics would mean copying HotSpot's stubs, which are GPL and can't go in an MIT project (D59). Instead, the rig's reference is vanilla with HotSpot's flags `-XX:+UnlockDiagnosticVMOptions -XX:-UseLibmIntrinsic`. With them, `Math` matched `StrictMath` bit for bit on all 22 million arguments, so Calx can match that configuration exactly. The rig also records vanilla with default flags, and reports every case where the two differ (D60).

## Strictness

Calx's checker is stricter than Rust's: every rule is an error, no flag turns one off, and the only warnings are for deprecated APIs. The rules that are built are in [Strictness](reference/strictness.md), which links each to its feature's page. These apply to features that aren't built yet:

- **Unused imports** are errors, like unused names.
- **Unreachable code** includes code after `fail`.
- **Closures** end with their value, like blocks used as values. Only a function's body has to use `return`.

## Memory model

### Ownership

Built: owners, `Copy`, moves, `.copy()`, partial moves, patterns that take values apart, and freeing in reverse order of declaration ([Ownership](reference/ownership.md)), `Box<T>`, which owns a value on the heap, for recursive types ([Boxes](reference/boxes.md)), and `Shared<T>`, an immutable value with an atomic count of its owners, for data many regions and threads read: registries, config and the tick snapshot. Its value is the read-only place `s.value`, it holds only what's `Send`, and nothing can change it ([Shared values](reference/shared.md)).

### Views

Built: the three parameter modes, views that can't be moved, stored or returned, pattern names that are views, `match mut`, `if let ... = mut` and `let ... = mut place else`, whose names are `mut` views of a place's parts ([CLX-233](reference/patterns.md#changing-the-parts-in-place), CLX-245), `if let v = m.find(k)`, whose names are views of a table's value where it is, found with one lookup ([CLX-228](reference/maps.md#finding-a-value)), the rule against passing a `mut` value twice in one call, and `for` loops that keep only what they go over from changing, so a loop over one field lets the body change the others (D106) ([Functions](reference/functions.md#parameter-modes), [Ownership](reference/ownership.md#views), [Control flow](reference/control-flow.md#looping-over-a-field)). Still to build:

- **Views are second-class.** Besides not being stored or returned, they can't be captured by a closure that outlives the call, or sent. So the compiler never needs lifetimes. It only checks each function body on its own.
- **No overlapping mutable views.** Within a function, a `mut` view and any other view of the same value can't both be in use. The Calcite sketches hit this four times, and each time it was a real aliasing bug.
- **Projections.** `p.data(Homes)` or `r.chunks[c]` can return a view into the receiver, valid for the expression or for a `let` binding in the same block.
- **`checkout`.** This is for the element-and-owner case:

```calx
fn tick_all(r: mut Region) {
    for id in r.entities.ids_at_start() {
        checkout e = r.entities[id] else continue
        tick_entity(mut e, mut r)     // e and r are separate now
    }                                 // e goes back here, in its place in the order
}
```

`checkout x = c[key]` takes one element out of a collection until the end of the enclosing block, and puts it back at the same position in the collection's order. While it's out, `c[key]` gives `none`. `checkout x = s.field` does the same for an optional field, and the compiler stops `s.field` from being used inside the block.

### Memory safety

- **Bounds checks** on every index. The compiler removes the ones it can prove, such as `for i in 0..xs.len()`.
- **No pointers in safe code.** No pointer arithmetic, no casts between unrelated types, no uninitialized values: every variable is assigned before use, and struct fields take their defaults.
- **No data races.** The only parallelism is `parallel for` ([Region actors](#region-actors-and-messages)), and its capture check makes races impossible.
- **`restrict`.** Since `mut` views never overlap, the emitter marks every view and owned-value pointer parameter `restrict` in C, which closes Rust's main codegen advantage (D26).
- **Views are always valid.** Every function starts by telling clang that each view parameter points at a whole, live, aligned value (`CX_VIEW`, from `__builtin_assume_dereferenceable` and `__builtin_assume_aligned`). Views can't be stored or outlive what they view, so that holds for the whole call. Clang can then read a view's fields once before a loop rather than on every pass, even after inlining, which Rust's `dereferenceable` parameter attributes don't survive (D89).
- **Lists in locals stay in registers.** A list or a deque grows by a cold call given copies of its fields, not their addresses, so clang keeps a local list's pointer, length and capacity in registers. Had their addresses gone to a call, they'd be read back after every store of a byte or an `i64`, either of which might be one of them as far as clang can tell (D158). A function with a loop that's given a list, a deque or a `String` to change, or a struct that holds one, works on a copy in a local, written back as it returns, since through the view the same reads come back, `restrict` or not. Of a struct, it copies the fields it names, or all of it if it uses it whole, and only up to 8 scalars, a scalar at a time. Nothing else can see the value in between, since `mut` views never overlap, and a panic either ends the program or, inside `isolate`, abandons the value with the rest of what the code inside made (D159).

### `unsafe`

Built: `unsafe` blocks, `unsafe fn`, raw pointers and their methods, `addr_of` for a pointer to a place (CLX-717), `null_ptr<T>()` and pointers and C functions made from addresses, `addr.to_ptr<T>()` and `addr.to_fn<F>()` (CLX-389), calling C functions ([Unsafe code and C functions](reference/unsafe.md)), `--safe-only` enforcement forbidding `unsafe` and `extern` outside `std` and blessed SDK ABI glue modules (`--allow-unsafe-module` / `calx.toml` `allow_unsafe_modules`), and `--plugin` metadata stamping (`calx_plugin_info` with `trusted_required`, `abi_version`, `calx_version` and symbol table, CLX-620). A host inspects `calx_plugin_info()` before calling `calx_init()` and refuses untrusted plugins with `trusted_required = true` (D15, D23). That check protects against mistakes, not against a hostile binary: a native plugin is machine code, so trusting it is trusting whoever built it. WASM is the sandbox for code nobody vouches for. Still to build:

- Unchecked indexing and reinterpreting bytes inside `unsafe`, and pointers inside other types.

### Arenas and plugin memory

Built: `Arena`, whose lists take memory from its chunks and are freed all at once by `reset()`, and `ArenaList<T>`, which can only be a variable or a view parameter, so the checker keeps it from outliving its memory without lifetimes ([Arenas](reference/arenas.md)). Calcite uses one per region per tick for temporary data. **Every plugin instance allocates from its own heap** ([std.plugin](std/plugin.md), CLX-74): while a plugin's call runs, every allocation on its thread comes from the heap the host gave it. `Heap.run` is for region code, which keeps no state (D42): what it gives back is copied out and the heap is reset after each call. An `Instance`, as the global instance is, keeps its state in its heap from one call to the next. A call that panics resets its heap, so every block it made is freed at once, without dropping a value, and a debug build's leak check still finds nothing after any number of them. The checker keeps what a call is given or gives back to memory alone, with no pointers, queues, threads or `Shared` values that could outlive the heap. Still to build:

- Other values from an arena, such as maps and strings, once there's a use that a list doesn't cover.

### Contracts

Built: `@no_alloc`, `@no_blocking`, `@no_hidden_copies`, `@bounded`, `@no_panic` and `@realtime` hold a function, and all it calls, to [what they say](reference/contracts.md). The compiler works it out from the C it generates and a table of what the runtime's own functions do, so a build is refused for what the program really does, inserted drops and copies included, and code outside contracts needs no marks. What isn't known, such as a C function, breaks a contract unless an `@assume` with a reason says otherwise. A contract isn't a part of a function's type, changes nothing in the C, and promises no deadline. [std.probe](std/probe.md) counts the same things as a program runs, without the compiler.

## Panics

Built: what a panic does in a plain program, its stack trace, a static library's panics coming back to its host ([Printing and panics](reference/printing.md#panics), [embedding](reference/embedding.md#panics)), and [`std.panic`](std/panic.md): the context a thread pushes around its work, which a panic prints, a program's hook, which runs on a thread of its own at the first panic or crash, before the program ends (CLX-533, CLX-534), and `isolate`, which catches a panic around code that can't change anything outside it (CLX-535), and [`std.plugin`](std/plugin.md), whose calls stop alone when they panic or run past their budget of ticks, with their heaps freed (CLX-74, CLX-6). Calcite's dispatch and its disabling of a plugin that keeps panicking aren't built yet.

- A panic is a bug: a failed bounds check, a division by zero, `opt!` on `none`, `map[h]` on a stale handle, or `panic("message")`.
- Calx doesn't unwind, so it catches a panic only around code that can't have changed anything outside it, `std.panic.isolate`, and leaks what that code made rather than dropping it, since a half-written value isn't safe to drop. A panic with one of the runtime's locks held, or a stack that overflows outside code compiled from Calx, still ends the program. Expected failures are errors (`! E`).
- **A program's hook** owns what it uses, and the thread that panicked stops for good, so the hook can't read what that thread was half way through changing. The other threads keep running, so the hook can let a thread that saves files finish what it was given. SIGSEGV, SIGBUS, SIGILL, SIGFPE and SIGABRT, and on Windows an unhandled exception and `abort`, go to the hook too. The program ends when the hook does, or at its time limit.
- **In a plugin instance:** the panic unwinds to the host's dispatch point, which stops that instance and frees its heap. The region keeps ticking. A plugin that keeps panicking is disabled (D25). Native plugins unwind with a saved jump point at each dispatch, `cx_plugin_call`, and no destructors are needed because all of the instance's memory is in its heap ([std.plugin](std/plugin.md)). A stack that overflows in a plugin built with `--fuel` panics in Calx code, 512 KiB before the end of the thread's stack, so it's caught too. WASM traps.
- **In Calcite core:** a panic goes to Calcite's hook, which writes a crash report with the Calx stack trace ([stack traces](reference/printing.md#stack-traces)) and the context's entity or block, and lets the threads that save finish what they were given. Nothing the panicking thread may have been changing is saved.
- **Tick budgets** for plugins use the same path: a handler over budget is stopped like a panic (`P7.3`). Code built with `--fuel` counts a tick at each turn of a loop and each function entered, a `for` loop that can't leave early is charged its turns as it starts, and running out panics at `<budget>`, which code inside the call can't catch ([fuel](std/plugin.md#fuel), CLX-6). A build without `--fuel` has no ticks. A plugin library, always built with `--fuel`, counts its ticks against the host's budget once the host binds it (CLX-623).

## Strings

Built: `str` and `String`, literals as either, interpolation into a `String`, the basic methods, `==` and string patterns ([Strings](reference/strings.md)), and a `str` where a `String` is only looked at, as a view of its bytes ([CLX-141](reference/strings.md#a-str-where-a-string-is-wanted)). `for r in s.runes()` goes over Unicode scalar values and `for c in s.chars()` over UTF-16 code units, as Java sees the string. `s.java_hash()` is Java's `String.hashCode` and `s.utf16_len()` is its `length()`, both over UTF-16 code units ([Java's view](reference/strings.md#javas-view-of-a-string)), [`std.text.mutf8`](std/text-mutf8.md) encodes and decodes Java's Modified UTF-8, which NBT uses, and [`std.text.utf8`](std/text-utf8.md) reads bytes that may not be UTF-8 as Java does, with U+FFFD in place of what isn't. **Slicing is by byte offset**: `s[a..b]` panics unless the offsets are in order, in the text, and where runes start, and a `String`'s part is copied only where it's kept ([Slicing](reference/strings.md#slicing)). `to_lower_root` and `to_upper_root` match Java's `toLowerCase(Locale.ROOT)` and `toUpperCase(Locale.ROOT)`, final sigma included ([Changing the case](reference/strings.md#changing-the-case), D117). Still to build:

- `String` is always valid UTF-8, and `str` will be able to view part of a `String` past the statement, once a view parameter can hold one.
- **Interpolation** of a type with a `Display` of its own calls it ([Derived properties](#derived-properties)). Text with a prefix, such as `t"..."`, is handled by a library at compile time ([Codegen hooks](#codegen-hooks)).

## Collections

Two families: Java-compatible ones where vanilla's order can be seen, and fast native ones everywhere else.

### Java-compatible

These iterate in exactly the order the Java collections do, for the same sequence of operations, including across resizes:

| Calx | Java |
| --- | --- |
| `JavaHashMap<K, V>`, `JavaHashSet<T>` | `java.util.HashMap`, `HashSet`, including hash spreading, power-of-two tables, the resize split order and tree bins. Built: [Java's hash maps](reference/java-maps.md) (D105) |
| `LinkedMap<K, V>`, `LinkedSet<T>` | `LinkedHashMap`, `LinkedHashSet`, and fastutil's linked tables such as `Long2ObjectLinkedOpenHashMap`: the order keys went in, which no hashing changes, so it's Calx's own table with a list through it, with Java's `putFirst` and fastutil's `getAndMoveToFirst` and `removeLast`, and access order written as `move_to_last`. Built: [Linked maps and sets](reference/linked-maps.md) (D109) |
| `SortedMap<K, V>`, `SortedSet<T>` | `TreeMap`, `TreeSet`, and fastutil's tree tables such as `LongAVLTreeSet`: key order, which no tree's shape changes, so it's Calx's own B+ tree, with the nearest key on either side as `floor`, `ceiling`, `lower` and `higher`, and `subMap`, `headMap` and `tailMap` written as a loop over `range(a..b)`. A comparator is a key type with that `Order`. Built: [Sorted maps and sets](reference/sorted-maps.md) (D112) |
| `PriorityQueue<T>` | `PriorityQueue`, which vanilla drains its scheduled ticks from: a binary heap whose array is the order its iterator goes in, so it's Calx's own heap that moves the elements as Java's does, with the iterator's `remove` written as `remove_marked`. A comparator is an element type with that `Order`. Built: [Priority queues](reference/priority-queues.md) (D113) |
| `List<T>` | `ArrayList`, and fastutil's array lists such as `IntArrayList`: their order is the order elements went in, and how they grow can't be seen, since Java doesn't show a list's capacity, so the native `List` is them. It grows by doubling, where `ArrayList` grows by half. Built: [Lists](reference/lists.md) (D78, CLX-73) |
| `Deque<T>` | `ArrayDeque`, and the `Queue` and `Deque` vanilla keeps in a `LinkedList` or an `ArrayDeque`: their order is the order elements went in at each end, which growth never changes, so the native `Deque` is them. Built: [Deques](reference/deques.md) (D110) |
| `OpenHashMap<K, V>`, `OpenHashSet<T>` | fastutil's open hash maps and sets, `Long2ObjectOpenHashMap`, `Object2IntOpenHashMap`, `LongOpenHashSet` and the rest, the key type picking the class, with fastutil's hash mixing (`HashCommon.mix`), load factors, removal by shifting and shrinking, and the iterator's `remove` written as `remove_marked`, which gives the order fastutil's loop goes in. Built: [fastutil's hash maps](reference/fastutil-maps.md) (D107, D173) |

Keys hash with `JavaHash`: Java's `hashCode` for each type. It's built into the numbers, `bool`, `char`, `rune`, text and lists, as Java's boxes, `String` and `List` have it, and a struct or an enum writes its own, as a Java class does: Calcite writes it for vanilla's types, such as `BlockPos`. Built: [`JavaHash`](reference/java-maps.md#javahash).

### Native

| Type | Use |
| --- | --- |
| `List<T>` | A growable array. Built: [Lists](reference/lists.md) |
| `Map<K, V>`, `Set<T>` | A fast open-addressing hash map, for when order can't be seen. Built: [Maps and sets](reference/maps.md) |
| `LinkedMap<K, V>`, `LinkedSet<T>` | A map or a set that iterates in the order keys went in, which is Java's and fastutil's too. Built: [Linked maps and sets](reference/linked-maps.md) |
| `SortedMap<K, V>`, `SortedSet<T>` | A B+ tree map or set in key order, with ranges, which is Java's and fastutil's order too. Built: [Sorted maps and sets](reference/sorted-maps.md) |
| `SlotMap<T>` | Storage behind `Handle<T>`. Built: [Slot maps](reference/slot-maps.md) |
| `Deque<T>` | A growable ring, added to and taken from at both ends. Built: [Deques](reference/deques.md) |
| `PriorityQueue<T>` | A binary heap, least first, in Java's order. Built: [Priority queues](reference/priority-queues.md) |
| `Box<T>` | One value on the heap, for recursive types. Built: [Boxes](reference/boxes.md) |
| `BitSet` | |

**Native maps are deterministic (D56).** There's no random hash seed per process, so the same operations always give the same iteration order. Code that iterates a native map by mistake where the order shows still gives the same answer with any thread count and in every replay, even if it doesn't match vanilla.

## Region actors and messages

Actors are the only concurrency model **for game state**. Network I/O, chunk loading and worldgen workers are Calcite core services that talk to the tick loop through queues, written with `unsafe`, and plugins never see threads (D49). Built: [std.thread](std/thread.md) (D121). `Thread.spawn(task)` needs `unsafe` and starts a thread that runs a `Task`, and `Receiver<T>()` and its `Sender<T>` ends are typed queues whose messages move between threads. A queue can't be used inside a `parallel for`.

### Actors

Built: [std.mail](std/mail.md) (D115). An actor is a plain struct that a `parallel for` runs, holding an `Outbox<D, M>` for what it sends and an `Inbox<M>` for what it's sent. At the barrier, `Mail` collects the outboxes in ascending sender id and gives the letters back in delivery order. It panics if a sender comes out of order, so the order is checked, not just promised. A message is `Send`.

- Actors are values that live in a collection, not threads, and spawning one is adding it to the collection.
- There's no `actor` keyword and no `send` statement. An earlier design had both, with `send dest msg` appending to the current actor's outbox. An outbox the actor holds as a field does the same work without hidden state, and the capture check already keeps each outbox to its own iteration (D49).
- The destination type `D` is the library's: Calcite's is an enum of the global actor, a region, a chunk with `load`, and a player with `keep`. The library decides how a destination is routed at the barrier, as in the tick sketch.

### Parallel loops

Built: see [Parallel loops](reference/parallel.md) and [std.pool](std/pool.md). `parallel for k in a..b { }` runs on the runtime's pool, each iteration changing only places it indexes with `k`, and the capture check makes the result the same at any thread count (D21). `parallel for x in mut xs { }` gives each iteration a mutable view of its own element, and nothing else in the body reaches `xs` ([over the elements](reference/parallel.md#over-the-elements), D116). A loop inside another gets the threads the outer one has no work for ([loops inside loops](reference/parallel.md#loops-inside-loops)). A loop goes over a slot map's values, and a map's or a set's keys and values, with `in mut` over `m.values()` ([over slot maps, maps and sets](reference/parallel.md#over-slot-maps-maps-and-sets)), and `parallel(pool) for` runs on a `Pool` the program made ([on a pool of its own](reference/parallel.md#on-a-pool-of-its-own), CLX-71):

```calx
fn step(pool: Pool, counters: mut SlotMap<Counter>, bonus: Shared<Config>) {
    parallel(pool) for c in mut counters {
        c.total += bonus.value.amount // bonus is shared, so every iteration may read it
    }
}
```

Still to build:

- Reading values that are `Share` while something else changes the collection they came from, once shared values exist.

### Lockstep ticks

- The runtime provides the barrier, outboxes and ordered delivery. Calcite's tick loop decides the phases: packet phase, global phase, world phase, barrier (D50). The loop itself is ordinary code; see the tick sketch.
- **Delivery order** at a barrier is ascending sender ID, then send order (D20). The global actor is sender 0.
- **No hidden timing.** Nothing in safe Calx can see time, thread IDs or scheduling order. The clock is an `unsafe fn` ([std.time](std/time.md)), and the wall clock comes into Calcite as a recorded input (D44, D54). So region split and merge decisions can only depend on world state (D22).

### Region scoping

Region scoping is enforced at compile time, for Calcite and for native plugins, by three rules together:

- Views can't be stored or sent.
- A `parallel for` body can't reach outside its element.
- A message holds only `Send` values.

So nothing one region can name belongs to another. WASM plugins get the same rules checked at run time by the host, since their compiler isn't Calx's.

## Modules and builds

Built: see [Modules](reference/modules.md), with [a module's items through its name](reference/modules.md#a-modules-name), `import std.path`, then `path.join(a, b)` (CLX-138), and [the calx command](reference/command.md). A [library](reference/libraries.md), built with `calx build --lib`, exports functions marked `@export`, which a program opens while it runs and finds by name and type: the type is checked down to every struct's fields, and the library uses the program's runtime, so its memory, output and panics are the program's (D123). That's what a native plugin is. On Windows, sources, outputs and a cache at paths past the 260 characters Windows' file functions take build as any others, and `std.fs` reads and writes them (CLX-209). A Windows program or library carries a version resource, from its package's calx.toml or its file's name, and a manifest, and keeps its debug info in the PDB alone, as Visual Studio's do, since Microsoft Defender's models took some programs without them for malware; `calx doctor` says what Defender took from the cache (CLX-414). [Packages](guide/packages.md) are built (CLX-370): a package is a folder with a `calx.toml` giving its name, version and dependencies, by `path` or by `git` URL with a `tag`, `branch` or `rev`, and `calx.lock` pins each git one to a commit, so builds after the first use the same code, offline too. A package's modules are found under its own root, and a program imports them under the package's name: `spar.window` is spar's `window.calx`, and `spar` its `spar.calx` ([modules](reference/modules.md#packages)). The program's package is the one whose calx.toml is nearest its main file. Still to build:

- **The registry**, Quarry (CLX-75), for dependencies by name and version range rather than by path or URL.
- **The standard library as a package**, as Calcite and each plugin can be now. It's still `std`, found under the Calx home ([modules](reference/modules.md#the-standard-library)).
- **Merging instances.** Each module's file has its own copy of the generic instances it uses. Release builds can have the linker fold identical copies (`-ffunction-sections` with identical code folding).
- **Targets:** `x86_64-windows`, `x86_64-linux`, `aarch64-linux`, `aarch64-windows` and `aarch64-macos`, on Apple Silicon from macOS 14, are built, each released and tested on GitHub's runners (D612, superseding D7), and `wasm32` (`wasm32-unknown-unknown`) builds from any host with clang and `wasm-ld` (CLX-7). `armv7-linux` (`armv7-unknown-linux-musleabihf`), 32-bit Arm with NEON, builds static programs from any host given musl for it, in `CALX_SYSROOT` (CLX-936), with 32-bit `usize` and pointers and the native runtime. A Mac also builds for `aarch64-ios` and `aarch64-ios-sim`, iOS 18 and later on an iPhone and the simulator, with `--target` (CLX-409, CLX-408); building for another native system from any other host isn't done yet. Release builds use x86-64-v3 on x86, `apple-m1` on macOS and the simulator, `apple-a12` on iOS `armv8.2-a` on Arm Linux and Windows and `armv7-a` on `armv7-linux`, unless `--cpu` or `CALX_CPU` picks an older level: `x86-64` or `x86-64-v2` on x86 and `armv8-a` on Arm (CLX-381). On macOS the SDK comes from Apple's Command Line Tools, and for iOS from Xcode, through `xcrun`. On `wasm32`, `usize` and pointers are 32 bits, a freestanding linear-memory runtime (`runtime/calx_wasm.c`) backs strings, collections, formatting and pure stdlib modules (`std.nbt`, `std.json`, `std.toml`, `std.math`, `std.java.math`, `std.hash`, `std.bytes`, `std.random`, `std.zlib`, `std.zstd`, `std.xz`, `std.bz2`, `std.image.jpeg`), OS-only modules (`std.fs`, `std.net`, `std.process`, `std.thread`) are rejected at compile time, `@import_module("module")` declares WebAssembly host imports on `extern "C"` blocks or functions (ignored on native targets so the same source builds both ways), `@export_c` exports entry points, and panics call an optional host `calx_panic` import before trapping.

### Build speed

Building and running Calx code has to be fast. The design choices that make it so:

- **A fast front end.** Lexing, parsing, checking and emitting C use arena allocation and interned names, with no heap allocation per node and no whole-program analysis beyond what monomorphization needs. After an edit, the front end checks the changed modules and those that import one whose interface changed, and everything where it can't tell what the edit reaches ([what's checked again](design-notes/faster-rebuilds.md)).
- **Clang only where the C changed.** Each module becomes its own C file, but for small modules in a program of many, which share some, and large ones, which have several. An object is cached under a hash of the C text, the flags and the clang version, so C that's unchanged is never compiled again, and changed files compile in parallel. At most one clang runs for each logical processor on the machine, counting those of every calx building at the same time, whatever temporary folder each is given, so many builds at once share the processors rather than start hundreds of clangs between them (CLX-205).
- **The runtime is built once** per target and build mode, and reused.
- **Debug builds use `-O0`** with line tables only. Release builds use `-O3` (D89), and ThinLTO, which optimizes the program as a whole when it links, so calls between modules inline as calls within one do (D99). lld caches each file's machine code, so after an edit only the files it could change are compiled again.
- **Only what's reached is linked.** Each function and piece of data is in a section of its own, and the link drops those nothing reaches, an embedded table nobody reads included, so a program is as small as what it uses (CLX-249).
- **lld links** on both platforms, since it's several times faster than the default linkers. A link too long for a Windows command line, which can be no longer than 32,767 characters, as one of a few hundred modules from a cache at a long path is, takes its arguments from a response file (CLX-208).
- **Lean C.** Emitted code includes only Calx's small runtime header, never `windows.h` or other large system headers.
- **Nothing changed, nothing done.** A build keeps a record of every file it read, with its size and time, and a later one that finds them all as they were runs, places or tests the program it made, without reading or checking anything (CLX-242).

Build time is tracked like run time (D34): [`bench/build.calx`](../bench/build.calx) times checking and building a large generated program, `calx run` on a small one, and rebuilding the tick benchmark after a change. CI runs it on every push, and the results on the reference machine are in `bench/results/`.

## FFI

Built:

- `extern "C"` declarations and calls, with integers, floats, `bool` and pointers ([C functions](reference/unsafe.md#c-functions)).
- `@link("mpv")` on an `extern` block or a C function links the C library it names when the program calls one of them, for every system or the one `os:` names, and `@link(framework: "Cocoa")` a macOS framework; `calx build -l` and `-L` name libraries and folders to look in, and a program finds a shared library beside itself as it starts ([linking a C library](reference/unsafe.md#linking-a-c-library), CLX-331).
- `@link_name("memmove")` on a C function calls that C function under the declaration's own name and with its own types, which needn't match another module's declaration of it; calls go through its address, so clang applies nothing it knows of the function's other declaration to them ([another name or other types](reference/unsafe.md#another-name-or-other-types), CLX-737).
- A package's calx.toml lists C, C++ and Objective-C files under `[c]`, which the build compiles with its clang and links, with include folders, macros, options, libraries, frameworks and pkg-config names, for every system or one ([C and C++ in a package](guide/packages.md#c-and-c-in-a-package), CLX-371).
- Pointers in struct fields, and in the parameters and results of `unsafe fn`s and `@export_c` functions, with `cast`, `addr` and `*T` going where `*const T` is wanted (CLX-332). A `@handle` struct's `drop`, generic or not, gives back what C gave it ([owning what C gave](reference/unsafe.md#owning-what-c-gave)).
- `@repr(c)` on a struct lays it out by C's rules, so C functions and `@export_c` ones take pointers to it, and a library's header declares it and checks that the host's compiler lays it out the same way ([structs C reads](reference/unsafe.md#structs-c-reads)). `@repr(c_union)` makes one a C union, whose fields share their bytes and are used in `unsafe` ([unions](reference/unsafe.md#unions), CLX-335). C's names for its types, such as `c.int`, and `CStr` for its strings are in [std.c](std/c.md). Other structs' layout is the compiler's choice. `@repr(c)` on an enum with a representation puts a type of its width and a constant for each variant in the header ([enums](reference/embedding.md#enums)); a function still takes the number.
- `extern "C" fn(...) -> T`, the type of a C function's address, which Calx calls, passes to C, and makes from an address C gave with `p.to_fn<F>()`, or from a `usize` with `addr.to_fn<F>()` (CLX-389) ([C function values](reference/unsafe.md#c-function-values), CLX-333).
- `@export_c("name")` exports a Calx function with the C ABI, for C code to call, on any thread, the runtime's or not; one called before the runtime starts is refused ([calling Calx from C](reference/unsafe.md#calling-calx-from-c), CLX-333). A Calx plugin doesn't need it: [`@export`](reference/libraries.md) exports a function with Calx's own ABI, whose type the host checks when it finds it (D123). `Box.into_ptr` and `to_box` give C a Calx value to hold, and `unsafe impl Send` vouches for a struct's pointers going to another thread, a generic one's for the types that are `Send` themselves.
- [std.memory](std/memory.md#global)'s `Global<T: Send>` keeps one value of a type for the whole process, for a callback C makes with nothing of the caller's, such as a static library's `@export_c` function whose host holds no pointer of the library's (CLX-738). `unsafe fn put(own T)` moves a value into the type's one cell, and `unsafe fn take() -> T?` moves it out, lent to that thread until it's put back: a `take` on another thread waits, and one on the same thread gives `none`, as a callback that comes back in does. Both are `unsafe`, since which thread gets the value first depends on timing (D88). The value has one owner the whole time, and the code that took it changes it as its own local, so nothing aliases it and no view of it is kept (D76, D48), and the cell is the lock, so no program writes one. A `static` item was left out: a new kind of item whose initializers need an order, a place any function could name while a `mut` view of it is in use, and locking left to each program. So was a `Leaked<T>` with `addr` and `from_addr`, which still passes an address through C, and couldn't give the `mut` view its callers want, since a view can't be returned. Cells are per binary, so a library the program opens has its own, given up as it's closed; they're emptied as the program, each test and a static library's run end, and can't be used inside a `parallel for` or a plugin's call.
- [std.c](std/c.md)'s `CLibrary` opens a C library while the program runs, from a path or by the name the system finds it under, gives the address of a function in it for `to_fn`, and closes it, in programs and static libraries, on Windows, Linux and macOS; iOS refuses a library the app downloaded, and the error says so (CLX-477).
- `calx build --staticlib`: a `.lib` or `.a` with the runtime and the `@export_c` functions, a C header for them, and `calx_init` and `calx_shutdown`, which a C, C++, Rust or Swift program links ([C libraries and plugins](reference/embedding.md), CLX-334). A panic in one comes back to the host, from the call it happened in with `@export_c(on_panic: ...)`'s value, through `calx_on_panic` and `calx_panicked`, and stops the library until `calx_init` starts it again; its threads are told ([panics](reference/embedding.md#panics), CLX-407). An `@on_load` function in its main file runs as the system loads the library, after the library has started its runtime, so a host that knows nothing of Calx, such as a program it's preloaded into, needn't call `calx_init`; the same goes for `--cdylib` ([starting as the library loads](reference/embedding.md#starting-as-the-library-loads), CLX-736).
- `calx build --cdylib`: the same C-ABI library as a shared library (`.so`, `.dll` + `.lib`, `.dylib`) with hidden internal symbols and a generated C header ([shared libraries](reference/embedding.md#shared-libraries-cdylib), CLX-390). `calx_shutdown` ends the threads its loops ran on, so the host can close it and open it again ([unloading](reference/embedding.md#unloading)).
- `calx build --plugin`: a standalone C-ABI plugin built on `--cdylib`, enforcing `--safe-only` by default (with blessed SDK ABI glue opt-in via `--allow-unsafe-module` or `calx.toml`) and exporting `calx_plugin_info` with `trusted_required` metadata ([standalone plugins](reference/embedding.md#standalone-plugins-plugin), CLX-620). The descriptor's head, `abi_version`, `struct_size`, `trusted_required` and `fuel`, is readable from the file without loading it, with [std.plugin.file](std/plugin-file.md) (CLX-662). It's built with `--fuel`, and the descriptor's `bind` takes a host's runtime, so its calls inside the host's plugin calls count against their fuel, allocate in their heap and give their panics to them ([plugin libraries](std/plugin.md#plugin-libraries), CLX-623).
- `calx build --sealed` and `--trust-package DIR`: a build of source nobody has looked at, which runs none of its code and reads nothing outside it. Attributes, `embed`, `unsafe`, `extern` and C are for `std` and the packages the command names by their folders ([sealed builds](reference/unsafe.md#sealed-builds-sealed), CLX-968).
- `calx build --xcframework`: such a library for an iPhone and for the iOS simulator, in an XCFramework with a module map, which an Xcode project or a Swift package links, built on a Mac with Xcode ([iOS and Swift](reference/embedding.md#ios-and-swift), CLX-408).
- `calx build --target wasm32` and `@import_module("name")` on `extern "C"` blocks or functions: builds a freestanding `.wasm` module with `@export_c` exports and optional host imports (`calx_panic`, `calx_write`, `calx_random`), compiling the same plugin source to native C-ABI and `wasm32` (CLX-7).

Still to build:

- C functions that take or return an `@repr(c)` struct itself, not a pointer to it (CLX-939).
- A WASM build has no `extern` except the host's imports.

## Codegen hooks

Three kinds of generated code:

### Library-defined attributes

Attributes like `@packet`, `@command`, `@save` and `@message` are defined by libraries, not built into the compiler (D57). Built ([attributes](reference/attributes.md), D124): an attribute is a Calx function marked `@attribute`, which the compiler runs while it compiles. It reads the declaration it's on, as a `StructDecl`, `EnumDecl` or `FnDecl`, or a `Decl` for any of them, from [std.meta](std/meta.md), with literal arguments and the attributes on its fields, and returns the code to add as text, which is checked like the rest and shown by `calx expand`. The compiler builds the attributes into a native program of their own and caches their answers. The compiler itself knows `@track_caller` (D115), `@export` (D123) and `@attribute`.

```calx
/// Declares a packet. Generates its reader, its writer and its ID lookup.
@attribute("varint", "max")
pub fn packet(decl: StructDecl, id: i32, state: State, bound: Bound) -> Generated ! String {
    var g = Generated.new()
    g.add(try read_impl(decl, id, state, bound))
    g.add(try write_impl(decl, id, state, bound))
    return g
}
```

Still to build:

- **Build inputs.** An attribute may read files its package lists, such as the protocol report that gives packet IDs, and the cache key includes their text. Until then an attribute is expected to depend only on what it's given, which the compiler doesn't enforce.
- **Attribute blocks.** `name { declarations }` at the top level of a module applies the attribute `@name` to every declaration inside it. Calcite's plugin library defines `region` and `global` this way, so the plugin structure in the samples isn't built into the language.
- **Hidden parameters.** An attribute on a function may add parameters the caller supplies and bind names in the body. That's how a plugin handler sees `region`, `config` and `server` without declaring them: the host passes them in.
- **String prefixes** like `t"..."` work the same way: a function marked `@prefix("t")` gets the literal and its interpolations at compile time and returns an expression. The Calcite text library checks the tags this way.

### Effects

Built: [`@deterministic` and `@effects(...)`](reference/attributes.md#effects) hold a function, and all it calls, to what it says it depends on. The compiler works the rest out, so nothing else needs marking, and `calx effects` lists it. That's a check, not a part of a function's type: two functions that differ only in it have the same type.

### Tests

Built: `@test` functions ([testing](reference/command.md#testing)), and on top of them libraries, not language: properties with made-up inputs ([std.check](std/check.md)), every state of a small machine ([std.model](std/model.md)), every order of a program's threads ([std.schedule](std/schedule.md)), a clock, files and a network that a test decides ([std.sim](std/sim.md)), and logs that play a run back ([std.replay](std/replay.md)). The scheduler that `std.schedule` needs is in the runtime only of programs that use it.

### Generated data tables

Phase 2's converter writes vanilla's data as neutral JSON tables: block states, registries, items, packet IDs and the command tree ([Calcite's data generator docs](https://github.com/ellipog/calcite/blob/main/oracle/datagen/README.md)). Calcite's build turns them into Calx source, which compiles like any other module. That needs nothing special from the compiler, only that large constant arrays compile quickly. Block states are stored as arithmetic, each block's first state ID and its properties' value counts, so the tables stay small: 1,286 blocks and 121 properties on 26.3, not 35,723 rows.

### Debugging

Built: the emitter writes `#line` directives and both build modes keep line tables, so debuggers and profilers on Windows, Linux and macOS show Calx source lines, not the generated C ([build modes](reference/command.md#build-modes)). Editors get errors as you type ([editor support](reference/editors.md)). A panic writes its Calx stack trace, inlined calls, `parallel for` bodies and the libraries the program opened included ([stack traces](reference/printing.md#stack-traces)).

## Non-goals

What Calx leaves out, on purpose:

- **No garbage collector, no reference counting in safe code except `Shared<T>`, and no lifetimes.** Ownership and second-class views cover what Calcite needs.
- **No null and no exceptions.** Optionals and error values instead, and panics for bugs.
- **No classes or inheritance.** Structs, enums and interfaces.
- **No implicit conversions**, numeric or otherwise, and no implicit copies of anything that owns memory.
- **No threads, locks or atomics in safe code.** Only `parallel for`, and actors that it runs. Starting a thread takes `unsafe` ([std.thread](std/thread.md)), and threads share no memory, only queues and [rings](std/ring.md). Waiting for an event and taking a lock take `unsafe` too ([std.sync](std/sync.md)), and atomics are on pointers ([Unsafe code](reference/unsafe.md#pointers)).
- **No global mutable state** outside `unsafe`. Constants are fine, and [`Global<T>`](std/memory.md#global) keeps one value of a type for the process, which `unsafe` calls lend to one thread at a time (CLX-738).
- **No macros** beyond attributes and string prefixes, which are typed and run as Calx.
- **No reflection at run time.** What plugins need from it, such as encoding saved data, is generated at compile time.
- **No `async`/`await` in v0.** It may come back for plugins that wait across ticks (samples README).
- **No undefined behavior outside `unsafe`.** Every case C leaves undefined is either checked or defined above.

## Must checklist

| Must (from the plan and decision log) | Settled in |
| --- | --- |
| Generics and interfaces, monomorphized into C (D26) | [Generics](reference/generics.md), [Interfaces](reference/interfaces.md) |
| No null: absence is an optional type (D23) | [Optionals](reference/optionals.md) |
| Handle types for game objects, checked on use (D24) | [Handles](#handles) |
| Signed overflow wraps | [Integers](reference/integers.md) |
| Shift counts masked, `>>>` exists | [Integers](reference/integers.md) |
| `MIN / -1` and `MIN % -1` | [Integers](reference/integers.md) |
| Integer division by zero: pick a behavior | [Integers](reference/integers.md): panics (D55) |
| Float to int saturates, NaN to 0 | [Floats](reference/floats.md) |
| `char` unsigned 16-bit, `byte` signed | [Types](reference/types.md) |
| IEEE floats, no contraction, no fast-math | [Floats](reference/floats.md) |
| Transcendentals: `std.java.math` ported from fdlibm, matching `StrictMath` bit for bit, and a faster `std.math` | [Transcendental functions](#transcendental-functions) |
| Memory-safe outside `unsafe` (D23) | [Memory safety](#memory-safety) |
| `unsafe` and `extern` only for Calcite core and trusted plugins | [`unsafe`](#unsafe), [FFI](#ffi) |
| The emitter proves non-aliasing and emits `restrict` (D26) | [Memory safety](#memory-safety) |
| A plugin panic stops only that instance (D25) | [Panics](#panics) |
| No leaked memory when an instance stops | [Arenas and plugin memory](#arenas-and-plugin-memory) |
| UTF-8 strings, Java `hashCode`, UTF-16 length, Modified UTF-8 (D28) | [Strings](#strings) |
| Java-compatible `HashMap`, `HashSet`, `LinkedHashMap` and fastutil maps (D27) | [Java-compatible](#java-compatible) |
| Fast native collections where order isn't observable | [Native](#native) |
| Actors are the only concurrency model | [Region actors](#region-actors-and-messages) (D49) |
| Lockstep ticks (D19) | [Lockstep ticks](#lockstep-ticks) |
| Phases and delivery order (D20, D50) | [Lockstep ticks](#lockstep-ticks) |
| Same result with one thread and many (D21) | [Parallel loops](reference/parallel.md) |
| Split and merge depend only on world state (D22) | [Lockstep ticks](#lockstep-ticks): no hidden timing |
| Region scoping enforced at compile time | [Region scoping](#region-scoping) |
| Each module is its own C translation unit (D26) | [Modules](reference/modules.md), [Modules and builds](#modules-and-builds) |
| FFI: `extern`, C ABI, what trusted plugins unlock | [FFI](#ffi) |
| Codegen hooks: packets, data tables, `#line` | [Codegen hooks](#codegen-hooks) |
| What Calx leaves out | [Non-goals](#non-goals) |
| Stricter types than Rust (D63) | [Strictness](#strictness) |
| Fast builds and fast `calx run` (D64) | [Build speed](#build-speed) |
