---
title: Variables
description: Naming values with let and var, constants, and the rules against unused, unchanged and shadowed names.
---

# Variables

```calx
const LIMIT: i32 = 100

fn main() {
    let speed = 5            // let: never changes
    var distance = 0         // var: can be assigned again
    while distance < LIMIT {
        distance += speed
    }
    println("{distance}")    // out: 100
}
```

- `let name = value` declares a variable that never changes. `var name = value` declares one that can be assigned again, or have its fields and elements changed.
- A type can be given: `let x: u8 = 200`. Otherwise it's the value's type.
- Every variable has a value from the start. Calx has no uninitialized variables, so `let x: i32` alone is an error. A value that depends on a condition comes from an `if` used as a value: `let x = if c { 1 } else { 2 }`.
- A variable is visible from its declaration to the end of its block.

## Constants

`const NAME: T = value` declares a constant at the top level of a module. The type must be given, and the value must be known while compiling: literals, other constants and operators on them. Constants can be integers, floats, `bool`, `char`, `rune` or [`str`](#text-constants), or arrays, tuples and [structs](#struct-constants) of them, such as a table of coefficients or a point that stands for "none":

```calx
const STEP: i32 = 4
const WEIGHTS: [f64; 3] = [0.25, 0.5, 0.25]
const STEPS: [i32; 3] = [STEP, STEP * 2, STEP * 3]
const GRID: [[u8; 2]; 2] = [[1, 2], [3, 4]]
const NOWHERE: (i32, i32) = (i32.MIN, i32.MIN)

fn main() {
    var sum = 0.0
    for i in 0usize..3 {
        sum += WEIGHTS[i] * f64(STEPS[i])
    }
    println("{sum} {GRID[1][0]} {(1, 2) == NOWHERE}")    // out: 8.0 3 false
}
```

An integer constant is written into the code wherever it's used, so it costs nothing. A float, a `str`, an array, a tuple or a struct is a `static const` in C, in each file that uses it. An array of integers is written as plain numbers, and one of bytes as a C string, so a table of thousands of them adds little to a build. Reading an element of an array constant is bounds checked, at compile time when the index is a constant.

### Struct constants

A constant can be a struct whose fields can all be constants, from a struct literal of constants, with the fields it leaves out at their defaults, or from `Name()`, with all of them at theirs. It's a value like any other: its fields are read where it is, and it can be passed, compared, copied into a `var` and changed there, or be a field's default ([CLX-247](https://acta.aaenz.no/aaen-studios/clx#CLX-247)):

```calx
struct Point {
    x: i32
    y: i32
}

struct Style {
    name: str = "plain"
    origin: Point = ORIGIN
    scale: f64 = 1.0
}

const ORIGIN: Point = Point { x: 0, y: 0 }
const PLAIN: Style = Style()
const WIDE: Style = Style { name: "wide", scale: 2.0 }

fn main() {
    var p = ORIGIN
    p.x += 3
    println("{p.x} {p == ORIGIN} {PLAIN.name} {WIDE.scale} {WIDE.origin.y}")    // out: 3 false plain 2.0 0
}
```

A struct that holds a `String`, a `List` or anything else that owns memory can't be a constant, as a tuple holding one can't.

### Text constants

A constant can be a `str`, or hold some, from a string literal without `{...}`. Like the literal, it's a `String` where one is wanted, such as a `String` parameter or field, and that `String` points at the program's text, so nothing is copied or allocated. It also matches as its literal does. A constant can't be a `String`, since a `String` owns memory.

```calx
const GREETING: str = "hello"
const DAYS: [str; 3] = ["mon", "tue", "wed"]

struct Note {
    text: String = GREETING
}

fn shout(s: String) -> String {
    return s.to_upper_root()
}

fn main() {
    let note = Note {}
    println("{shout(GREETING)} {DAYS[1]} {note.text}")    // out: HELLO tue hello
    let word = "hello"
    let known = match word {
        GREETING => true,
        _ => false,
    }
    println("{known}")    // out: true
}
```

### File constants

`embed("file")` makes an array constant of a file's bytes, read when the program is built, as Rust's `include_bytes!` is. It's the constant's whole value, and the path is from the folder of the module it's written in. The array's elements are any integer type, and wider ones take the bytes little-endian, so a file of 4,096 bytes is a `[u8; 4096]`, a `[u16; 2048]` or a `[u32; 1024]`. The length must match the file's size, and the compiler says what it should be when it doesn't:

```calx
// file: main.calx
const PALETTE: [u8; 12] = embed("palette.txt")
const PAIRS: [u16; 6] = embed("palette.txt")

fn main() {
    println("{PALETTE[0]} {PALETTE.len()} {PAIRS[0]}")    // out: 114 12 25970
}
// file: palette.txt
red green b
```

The bytes go into the program through the assembler, never through the compiler or C, so even a big file costs a build little: on our machine, one of 16 MB added about 50 ms to a build that assembled it. The program is built again when the file changes. A table made ahead of time, such as a Unicode database, is best kept this way, as a file of bytes, where written as numbers in Calx the compiler would read it in every build that uses it.

The bytes are in a section of their own, which the link drops when no function the program calls reads the constant, so a module can embed several tables and a program carries only those it uses ([CLX-249](https://acta.aaenz.no/aaen-studios/clx#CLX-249)).

A constant made by `embed` is read like any other array constant, in a function, and a loop over it or a call that takes it reads it where it is, without copying it. Another constant can't be made from it, or from an element of it, as its bytes aren't known until the program is linked. The file must be there when the program is built, and its path can't hold `{...}`. A [`--sealed`](unsafe.md#sealed-builds-sealed) build refuses it, but in `std` and the packages it's told to trust.

## Assignment

`place = value` assigns to a variable, a field of one or an element of one. `place op= value` is `place = place op value`, for every arithmetic, bitwise and shift operator. Java's order holds: the place's parts, such as an index, are worked out first, then the value. On a struct or an enum, whose operator is an [interface's](interfaces.md#operators), the place is read and then set, so it can't hold a call.

`_ = value` evaluates `value` and discards it, for a result that isn't needed.

## Unused names

The compiler rejects names that do nothing (D63). Each of these is an error:

- A variable or parameter that's never read. A name starting with `_` says it's unused on purpose.
- A `var` that's never assigned again or changed. Declare it with `let`.
- A `mut` parameter that's never changed. Take it without `mut`.
- A function, struct or constant that's never used, unless it's `pub` or it's `main`.
- An [import](modules.md#importing) that's never used, unless it's of a module with functions for C to call.

Assigning to a variable isn't reading it, so a counter that's only ever increased is unused.

```calx
fn main() {
    let unused = 5        // error: `unused` is never used
    var fixed = 1         // error: `fixed` is declared with `var` but never changed; declare it with `let`
    var count = 0         // error: `count` is never used
    count += 1
    let _skip = 3
    println("{fixed}")
}
```

## No shadowing

A new variable can't take a name that's already visible: another variable, a parameter, a function, a struct, a constant or a built-in name. In ported code, a reused name is usually a bug.

```calx
fn main() {
    let x = 1
    if x > 0 {
        let x = 2     // error: `x` is already defined; Calx doesn't allow shadowing
        println("{x}")
    }
}
```

Two variables in separate blocks can have the same name, since neither is visible from the other.

Code an [attribute](attributes.md#the-code-it-generates) generates goes in the module, but its variables and parameters can take the names of the module's own functions, types and imports, and the module's variables can take the names of what the generated code imports. Neither side can see or rename the other's names, and each finds its own first.
