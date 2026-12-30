---
title: Attributes
description: Attributes a library defines as Calx functions the compiler runs - what they take and return, the code they generate, the cache, and calx expand.
---

# Attributes

An attribute is `@name` or `@name(...)` before a declaration. The compiler knows twenty-four itself: [`@track_caller`](printing.md#panics-that-name-the-caller), [`@export`](libraries.md#building-a-library), [`@export_c`](unsafe.md#calling-calx-from-c), [`@on_load`](embedding.md#starting-as-the-library-loads), [`@link`](unsafe.md#linking-a-c-library), [`@link_name`](unsafe.md#another-name-or-other-types), [`@target`](command.md#target-specific-functions), [`@import_module`](command.md#webassembly-wasm32), [`@handle`](ownership.md#handles), [`@repr`](unsafe.md#structs-c-reads), [`@test`](command.md#testing), `@attribute`, `@inline`, `@noinline`, `@cold`, [`@deterministic` and `@effects`](#effects), the six [contracts](contracts.md), `@no_alloc`, `@no_blocking`, `@no_hidden_copies`, `@bounded`, `@no_panic` and `@realtime`, and [`@assume`](contracts.md#c-functions). Any other comes from a library, and is a Calx function that the compiler runs while it compiles (D124). The function reads the declaration it's on and gives back code to add beside it. For example, a network library's `@packet` can write a packet's reader and writer from its fields, and the standard library's [`@json`](../std/json.md#json) writes a struct's JSON reader and writer.

```calx
// file: main.calx
import show.{show}

@show
struct Point {
    x: i32
    y: i32
}

fn main() {
    let p = Point { x: 3, y: 4 }
    p.show()
    // out: x = 3
    // out: y = 4
}

// file: show.calx
import std.meta.{StructDecl, Generated}

/// A `show` method that prints each field.
@attribute
pub fn show(decl: StructDecl) -> Generated {
    var lines = String()
    for f in decl.fields {
        lines.push_str(#"        println("#{f.name} = {self.#{f.name}}")"#)
        lines.push('\n')
    }
    var g = Generated.new()
    g.add(#"
        impl #{decl.name} {
            pub fn show(self) {
        #{lines}    }
        }
        "#)
    return g
}
```

The code is text, so an attribute is ordinary Calx and needs no special API to build it. [Raw strings](syntax.md#raw-strings) keep the code's braces and quotes as they are, and `#{...}` fills in the parts. `calx expand main.calx` shows what `@show` wrote:

```text
// `@show` on `Point`, at main.calx:3, in C:/Users/you/AppData/Local/calx/cache/expand/c8d56f910be4a26b3b105e12a0f42795/main.Point.show.calx
impl Point {
    pub fn show(self) {
        println("x = {self.x}")
        println("y = {self.y}")
    }
}
```

## Writing one

An attribute is a `pub fn` marked `@attribute`:

- **Its first parameter is the declaration**, as [std.meta](../std/meta.md) describes it: a `StructDecl`, an `EnumDecl` or an `FnDecl`. That says what the attribute can go on. A `Decl` is any of the three, for an attribute that goes on more than one kind: it matches on which it got, and fails for a kind it isn't for, as [`@cli`](../std/cli.md) goes on a struct and on an enum of commands.
- **Its other parameters are the arguments** a use gives it. Each is a `String`, an integer type, a `bool`, or an enum whose variants have no data.
- **It returns a `Generated`**: the code to add. One that can refuse a declaration returns `Generated ! String`, and fails with the reason, which is the error at the use.
- **Every parameter is looked at.** None is `mut` or `own`.
- **It's a function on its own.** It isn't generic, `unsafe`, in an `impl` or an interface, `@track_caller`, or `@export`.

```calx
// file: main.calx
import gen.{at_most}

@at_most(2)
struct Pair {
    a: i32
    b: i32
}

@at_most(2)    // error: `Triple` has 3 fields, and `@at_most` takes at most 2
struct Triple {
    a: i32
    b: i32
    c: i32
}

fn main() {}

// file: gen.calx
import std.meta.{StructDecl, Generated}

@attribute
pub fn at_most(decl: StructDecl, n: usize) -> Generated ! String {
    if decl.fields.len() > n {
        fail "`{decl.name}` has {decl.fields.len()} fields, and `@at_most` takes at most {n}"
    }
    return Generated.new()
}
```

The checker holds an attribute's code to the same rules as the rest, before anything runs it. One with errors stops the build, with its errors and an error at the first use: "`@x` can't run until the errors in the attributes' code are fixed".

## Using one

An attribute is imported like any function, and `@name` names it. It goes on a struct, enum or function at the top of a module, of the kind its first parameter reads.

```calx
// file: main.calx
import gen.{describe, Style}

@describe("p.", Style.Long, times: 2)
struct Point {
    x: i32
}

fn main() {
    let p = Point { x: 7 }
    p.describe()
    // out: p.x: i32 = 7
    // out: p.x: i32 = 7
}

// file: gen.calx
import std.meta.{StructDecl, Generated}

pub enum Style {
    Short
    Long
}

@attribute
pub fn describe(decl: StructDecl, prefix: String, style: Style, times: u8) -> Generated {
    var body = String()
    for f in decl.fields {
        var shown = "{prefix}{f.name}"
        if style == Style.Long {
            shown.push_str(": {f.ty.text}")
        }
        for _ in 0..times {
            body.push_str(#"        println("#{shown} = {self.#{f.name}}")"#)
            body.push('\n')
        }
    }
    var g = Generated.new()
    g.add(#"
        impl #{decl.name} {
            pub fn describe(self) {
        #{body}    }
        }
        "#)
    return g
}
```

- Arguments are given like a call's: by position, then by name. Each parameter needs one unless it has a [default](functions.md#default-values), which a use that leaves it out gives, and none is given twice. [`@cli(name: "count")`](../std/cli.md) is one: `@cli` alone names the program as `std.env.program()` does.
- Each argument is a literal, since the attribute runs before the program does:

| Parameter | Argument |
| --- | --- |
| `String` | A string literal, without `{...}` parts |
| An integer type | An integer literal, which may be negative. It must fit the type, and a suffix must name the same type |
| `bool` | `true` or `false` |
| An enum | One of its variants, as `Enum.Variant`, with the enum named as the using module sees it |

- An attribute with no arguments can be written `@show` or `@show()`.
- An unknown name is an error: "there's no attribute `@x` here", which says attributes are imported like functions. So is a name that isn't an attribute, and one on the wrong kind of declaration: "`@show` is for a struct, since its first parameter is a `StructDecl`".

## Attributes on fields

An attribute can read attributes on the fields of the declaration it's on, including the fields of an enum's variants. It lists their names in its `@attribute(...)`, and they need no definition of their own:

```calx
// file: main.calx
import gen.{columns}

@columns
struct Player {
    @column("player_name")
    name: String
    @column("hp")
    health: i32
    level: i32
}

fn main() {
    println(player_columns())    // out: player_name, hp, level
}

// file: gen.calx
import std.meta.{StructDecl, Generated}

@attribute("column")
pub fn columns(decl: StructDecl) -> Generated {
    var names = String()
    for f in decl.fields {
        var name = f.name.copy()
        for a in f.attributes {
            if a.name == "column" {
                name = a.args[0][1..a.args[0].len() - 1]    // the literal, without its quotes
            }
        }
        if not names.is_empty() {
            names.push_str(", ")
        }
        names.push_str(name)
    }
    var g = Generated.new()
    g.add(#"
        fn #{decl.name.to_lower_root()}_columns() -> String {
            return "#{names}"
        }
        "#)
    return g
}
```

- Each argument of a field's attribute reaches the attribute as written, such as `255`, `"hp"` or `MAX_LEN`.
- An attribute on a field that the declaration's attribute doesn't read is an error: "`@packet` doesn't read `@max`; the attributes it reads on fields are `@varint`". So is one on a field of a declaration with no attribute.

## The code it generates

- **It's items**: functions, `impl`s, structs, enums, constants and imports, as Calx text. `Generated.add` takes one or more, and an attribute can call it any number of times.
- **They go in the declaration's module**, as if they were written at its end, so they see what the module sees and can use its private items. An import the module already has is left out. Generated code can't have a `module` line.
- **It's checked like the rest.** An error in it is at its line in the generated file, with a note at the attribute: "in the code `@x` generated for `Y`". Editors get the error at the attribute, with that said in front of the message.
- **Its variables and parameters can take the module's names.** `@json` writes a parameter `text` and one called `path`, which is fine in a module with a function `text` or `import std.path`, and a module's variable can take a name the generated code imports. Inside the generated code, `path.len()` is its parameter's length. A variable can't take the name of another variable around it, in generated code too.
- **An item it generates may go unused**, since an attribute can't know which of them a program wants. Code written by hand still may not ([strictness](strictness.md)).
- **An attribute can ask for one to be used.** `g.require_use("Joined", message)` makes the build fail with `message`, at the attribute's use, when nothing outside the code generated with `Joined` names it ([std.meta](../std/meta.md#generated)).
- **It costs what the same code would cost written by hand**, since it's compiled like the rest.

## When it runs

Before the program is checked, the compiler finds the attributes' uses and builds the modules that define them, with the modules they import, into a program of their own. That program runs once for all the uses, as native code in a debug build, reads each declaration and gives back each answer. The compiler then parses the code into the using modules and checks the whole program.

- **An attribute can't be used in its own module**, nor in a module the attributes' code imports, since that module is needed before its attributes have run.
- **What an attribute prints goes to standard error**, after a line that names the use, to help whoever's writing it. Its standard output isn't the answer, so printing can't spoil it.
- **A panic stops the build**, with an error at the use: "`@x` stopped while it generated code for `Y`; it panicked: MESSAGE". A note follows for each frame of its trace, at its line in the attribute's code.
- **An attribute should depend only on what it's given**, since its answers are cached. It can read the declaration and its arguments, and nothing else is promised to stay the same.

### The cache

The answers are kept in the [cache](command.md#environment), under a hash of the compiler, every use with its declaration and arguments, and the text of the attributes' modules. A build of a program that hasn't changed them doesn't run them again. Each answer's code is in a file of its own there, named after the module, declaration and attribute, which is the file errors and traces in it point to.

| What changed (Windows, the example at the top) | `calx check` takes |
| --- | --- |
| Nothing | 48 ms |
| A declaration with an attribute on it | 101 ms: the attributes' program runs again, from the cache |
| The attributes' code, building it from a warm object cache | 0.24 s |

The cache keeps the expansions of the 256 programs used most recently, and deletes the rest.

## Optimization attributes

`@inline`, `@noinline`, and `@cold` can be placed on any function or method to guide release-build code generation (CLX-725):

| Attribute | Meaning |
| --- | --- |
| `@inline` | Marks the function `always_inline` in release builds |
| `@noinline` | Prevents inlining (`noinline`) |
| `@cold` | Marks the function as rarely executed (`cold`), keeping its code off hot paths |

At most one of `@inline`, `@noinline`, or `@cold` can be placed on a function.

```calx
@inline
fn add_one(x: i32) -> i32 {
    return x + 1
}

@noinline
fn double(x: i32) -> i32 {
    return x * 2
}

@cold
fn fallback(x: i32) -> i32 {
    return x + 100
}

fn main() {
    println("{add_one(4)} {double(3)} {fallback(1)}")    // out: 5 6 101
}
```

## Effects

`@deterministic` makes it an error for a function, or anything it calls, to depend on more than its arguments:

```calx
import std.time.{Timestamp}

@deterministic
fn tick(state: i64) -> i64 {    // error: `tick` is `@deterministic`, but it can read the clock or wait
    return next(state)
}

fn next(state: i64) -> i64 {
    return state + unsafe { Timestamp.now() }.unix_ms
}

fn main() {
    println("{tick(1)}")
}
```

The error's notes name each call on the way, here `next` and then `Timestamp.now`. Nothing else has to be marked: the compiler works out what each function can depend on, through calls, closures, function values, interfaces, `dyn` values, `parallel for` and a type's own `drop`, in every module. [`calx effects`](command.md#what-a-function-depends-on) lists it.

`@effects("clock", "files")` allows those and nothing else:

| Effect | A function that has it can |
| --- | --- |
| `"clock"` | read the clock, or wait |
| `"random"` | use the system's random numbers. A `Random` with a seed isn't one |
| `"files"` | use files |
| `"network"` | use the network |
| `"environment"` | read the arguments, the environment, how many processors there are, how much memory is used, or when and from what the program was built |
| `"processes"` | use other processes or signals |
| `"globals"` | use what the whole program shares, such as a `Global` |
| `"threads"` | use threads or queues |
| `"terminal"` | read standard input, or use the terminal |
| `"native"` | run C code, which Calx can't look into |
| `"addresses"` | tell where things are in memory: a pointer's `addr()`, which is another number each run |
| `"given"` | do whatever the types and functions it's given do. A type it also makes values of counts as its own |

```calx
import std.sim.{Clock, VirtualClock}

// It asks the clock it's given, and nothing else.
@effects("given")
fn deadline<C: Clock>(clock: mut C, wait: u64) -> u64 {
    return clock.nanos() + wait
}

@deterministic
fn simulated() -> u64 {
    var clock = VirtualClock { now: 100 }
    return deadline(mut clock, 5)
}

fn main() {
    println("{simulated()}")    // out: 105
}
```

- **On an interface's method**, it holds for each `impl` of it, and a call through the interface counts as no more than it allows. An `impl` that says something of its own has to keep to both.
- **On a C function**, or on an `extern "C"` block, it's what the function does. The compiler takes its word for it, since it can't look. A C function without one is `"native"`.
- **What it can do counts, not what it does.** A function that reads a file in one branch can use files. One that calls a function value it can't follow has the effects of each function in the program that the value could be.
- **Printing and logging with [`std.log`](../std/log.md) don't count**, since the program can't see what became of it. Reading its level, setting its destination or reading the panic context, with `panic.context` or as the `context`, `thread` or `trace` of a caught `Panic`, counts as `"globals"`.
- **A check that stops when its time runs out reads the clock**, such as [`std.model`](../std/model.md)'s, since a slower machine can get another answer.
- **A generic function is checked for each type it's used with**, and so not at all where it isn't used.
- **A type's own `==`, order, hash and `drop` count** in a function that uses the type. Its `Display` counts where one is printed.
- **A function value or a `dyn` from another program or library** is `"native"`: one that a library's `@export` functions are given, or that's found in a library the program opens. It counts wherever one of that type is called. `@effects("given")` allows it.
- **`caller()` doesn't count.** It's the place of the call, which is the same each run.
- **It costs nothing when the program runs.** The C is the same with it and without. A build takes longer: with one of these anywhere, each build looks at the whole program again.

Where a module imports an attribute of that name from a library, it's the library's on a struct, an enum or a function. On a method it's always the compiler's.

It's about what a function asks for, not about how `unsafe` code uses memory: code that reads memory it shouldn't can still give something else each time.

## calx expand

`calx expand FILE` prints what every attribute in the program generated: a line naming the use and the file the code is in, then the code. It doesn't check the program, so it works while the generated code has errors, which is when it's most useful. A program with no attributes that generate code prints "// FILE uses no attributes that generate code".
