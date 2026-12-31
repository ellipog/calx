---
title: Modules
description: Files as modules, where the compiler finds them, imports, pub, where impls go, how each module becomes its own C file, and the modules of packages.
---

# Modules

A file is a module. A program is its main file and every module that file imports, directly or not.

```calx
// file: main.calx
import shapes.{Square, area_of}

fn main() {
    let s = Square { side: 3.0 }
    println("{area_of(s)} {s.side}")    // out: 9.0 3.0
}

// file: shapes.calx
pub struct Square {
    pub side: f64
}

pub fn area_of(s: Square) -> f64 {
    return s.side * s.side
}
```

The examples on this page are several files each. A line `// file: NAME` starts each one, and the first is the one given to `calx run`.

## Where modules are

Module `a.b.c` is the file `a/b/c.calx` under the source root. The source root is the main file's folder, unless the main file starts with a `module` line, as in `module game.main`. Then the root is the folder that holds `game/`.

```calx
// file: game/main.calx
module game.main

import game.world.{spawn}

fn main() {
    println("{spawn(3)}")    // out: 6
}

// file: game/world.calx
module game.world

pub fn spawn(n: i32) -> i32 {
    return n * 2
}
```

- A file in a folder starts with its `module` line, and the line must match the file's place. A file at the root can leave the line out, and its name is the module's name. This way any file can be checked on its own, as editors do, and still find the root.
- Module and folder names match exactly, case included, on Windows as on Linux.
- Imports can't form a cycle. The error names the modules in the cycle.

## The standard library

Module `std.x` is `std/x.calx` under the Calx home (`CALX_HOME`, [the calx command](command.md#environment)), wherever the program is. It's imported like any module: `import std.io.{read, write}`. `std` is the standard library's name, so a program's own modules can't use it. Its modules have a page each ([std.io](../std/io.md)).

They're compiled like the program's own modules, each to its own C file, which the object cache keeps, so using one costs a build almost nothing after the first.

## Importing

`import a.b.{X, Y}` brings the `pub` items `X` and `Y` of module `a.b` into this one, to use as if they were declared here.

- Each imported name must be used, and it can't be a name this module declares or has already imported, since there's no shadowing.
- `import a.b.{X as Y}` brings `X` in as `Y`, for two modules that use one name. An item is imported once, under one name, and `X as X` is an error.

```calx
// file: main.calx
import geo.{area as square_area}
import circle.{area}

fn main() {
    println("{square_area(2.0)} {area(1.0)}")    // out: 4.0 3.0
}

// file: geo.calx
pub fn area(side: f64) -> f64 {
    return side * side
}

// file: circle.calx
pub fn area(r: f64) -> f64 {
    return 3.0 * r * r
}
```

- A type's methods and its interfaces' functions come with the type. Once a module has a `Square`, its `pub` methods work, and so do the functions of every `pub` interface it implements, without importing anything more.

## A module's name

`import a.b` brings in the module itself, as `b`, and its `pub` items are then `b.X`: functions, constants, types, interfaces and enums with their variants, in code, in types and in patterns. A script reads better with the module named at each call, as Python's `os.path.join` and `json.loads` are.

```calx
// file: main.calx
import geo.shapes
import std.path

fn area_of(s: shapes.Square) -> f64 {
    return s.side * s.side
}

fn main() {
    let s = shapes.Square { side: 3.0 }
    let k = shapes.Kind.Flat(2)
    let name: String = match k {
        shapes.Kind.Round => "round"
        shapes.Kind.Flat(n) => "flat {n}"
    }
    println("{area_of(s)} {shapes.double(s).side} {name} {shapes.LIMIT}")    // out: 9.0 6.0 flat 2 10
    println(path.join("logs", "today.txt"))    // out: logs/today.txt
}

// file: geo/shapes.calx
module geo.shapes

pub const LIMIT: i32 = 10

pub struct Square {
    pub side: f64
}

pub fn double(s: Square) -> Square {
    return Square { side: s.side * 2.0 }
}

pub enum Kind {
    Round
    Flat(i32)
}
```

- `import a.b as c` brings it in as `c`. `b as b` is an error, as `X as X` is.
- The module's name follows the rules of any other name: it must be used, a module is imported once, under one name, and nothing else here can be called the same, since there's no shadowing. So a function with a parameter named `path` can't be in a module that imports `std.path` as `path`. Import it under another name, `import std.path as paths`, or import its functions by name.
- `b.X` is a second name for what `import a.b.{X}` brings in, so a module that imports `X` by name writes `X`, and `b.X` is an error that says so. Both imports can be there: `import std.json.{Json}` beside `import std.json` gives `Json`, and `json.parse`.
- `b` alone isn't a value or a type, and `b.X` must be `pub` in `a.b`. The errors say which module was searched: "`std.path` has no `nope`".
- An attribute is used by its name, so it's imported by name: `import std.json.{json}`. Then `std.json` itself needs another name: `import std.json as js`.

## `pub`

What other modules can see:

| Declared | Seen from other modules when |
| --- | --- |
| A function, struct, enum, interface or constant | It's `pub` |
| A struct's field | The field is `pub` |
| A function in an `impl` block | It's `pub` |
| An enum's variants | Always, with the enum |
| An interface's functions and constants | Always, with the interface |

A private field can be read and set only in its module. A literal in another module can leave it out only if it has a default, so a struct with a private field and no default can be built only in its own module, by the functions it provides:

```calx
// file: main.calx
import bank.{Account}

fn main() {
    var a = Account.open()
    a.deposit(5)
    println("{a.balance()}")    // out: 5
}

// file: bank.calx
pub struct Account {
    cents: i64
}

impl Account {
    pub fn open() -> Account {
        return Account { cents: 0 }
    }
    pub fn deposit(a: mut Account, n: i64) {
        a.cents += n
    }
    pub fn balance(self) -> i64 {
        return self.cents
    }
}
```

```calx
// file: main.calx
import bank.{Account}

fn main() {
    let a = Account.open()
    println("{a.cents}")    // error: field `cents` of `Account` is private to `bank`
}

// file: bank.calx
pub struct Account {
    cents: i64
}

impl Account {
    pub fn open() -> Account {
        return Account { cents: 0 }
    }
}
```

A `pub` function's parameters and result, a `pub` struct's `pub` fields and a `pub` enum's variants can't have a type that isn't `pub`, since other modules couldn't name it. `pub` items are never reported as unused (D74).

## Where impls go

- Methods for a type go in the type's module: `impl Square` belongs with `struct Square`.
- An impl of an interface goes in the interface's module or the type's. An impl for a primitive, `String`, a list or an array, such as `impl Shape for i32`, goes in the interface's.

So there's one place to look for each impl, and two modules can't implement one interface for one type in different ways.

## In C

Each module becomes one C file, named after it, such as `game_world.c`. It's compiled to its own object, and the objects are linked into the program. A module's file holds:

- the module's functions;
- a `static` copy of each generic instance those functions use, so every file compiles by itself, in parallel with the others;
- the type definitions, constants and declarations those name, and nothing else.

Since a file holds exactly what it uses, its text changes only when something it uses changes, and the [object cache](command.md#fast-builds) compiles only those files again. The front end still checks the whole program every time.

A function is `static` unless another module's file calls it, which lets clang inline it and drop it. Release builds inline across files too, when they link (ThinLTO, D99), so splitting code into modules costs nothing at run time. An item's C name starts with its module's: `Square` in `geo.shapes` is `geo_shapes__Square`. `calx emit-c` prints each file after a line `// ---- NAME.c`, and `-o` with a folder writes them there.

## Packages

A package is a folder with a `calx.toml` giving its name, its version and the packages it depends on, by path or by git URL ([packages](../guide/packages.md)). The calx.toml nearest the main file, in its folder or one above it, is the program's, and the program can import the modules of each package it lists:

- Module `x.y` of the package `spar` is the file `x/y.calx` under the folder spar's calx.toml is in, and the program imports it as `spar.x.y`. Spar's file `spar.calx` is the module `spar`.
- In a package's own modules, names are the package's: in spar, `import x.y` is its `x/y.calx`, and a module in a folder starts with its `module` line as in any program, `module x.y`. A name a package's calx.toml lists is that package's, in that package only.
- A module's whole name, in errors and in C, is the one the program imports it by, so spar's `window` is `spar.window`, and its C names start with `spar_window__`.
- A package can import only the packages its own calx.toml lists. One the program has only through another package is an error that says to list it.
- A program has one package of each name: two dependencies named `util` that are different folders, or different commits, are an error naming both. Two that are the same folder, or the same commit of the same repository, are one package.
- A module of the program's own can't have a package's name, and packages can't depend on each other in a cycle.

`std` isn't one of them: it's the standard library's name, which no package can have. With no calx.toml above the main file, a program is its own modules, as above. How git dependencies are fetched and pinned is in [the calx command](command.md#packages).
