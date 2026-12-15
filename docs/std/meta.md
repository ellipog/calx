---
title: std.meta
description: Declarations as data for attributes - StructDecl, EnumDecl, FnDecl and Decl with their fields, variants and parameters, and Generated, the code an attribute returns.
---

# `std.meta`

What an [attribute](../reference/attributes.md) reads and returns. The compiler gives an attribute the declaration it's on as one of three types, `StructDecl`, `EnumDecl` or `FnDecl`, or as a `Decl`, which is any of them, and the attribute returns a `Generated` with the code to add (D124).

```calx
// file: main.calx
import gen.{variants, logged}

@variants
enum Shape {
    Circle(f64)
    Rect { w: f64, h: f64 }
    Dot
}

@logged
fn twice(n: i32) -> i32 {
    return n * 2
}

fn main() {
    println(shape_variants())    // out: Circle(f64), Rect { w: f64, h: f64 }, Dot
    println("{twice_logged(21)}")
    // out: twice(n: i32) -> i32
    // out: 42
}

// file: gen.calx
import std.meta.{EnumDecl, FnDecl, Generated, TypeKind}

/// A function that lists the variants, as they're written.
@attribute
pub fn variants(decl: EnumDecl) -> Generated {
    var names = String()
    for v in decl.variants {
        if not names.is_empty() {
            names.push_str(", ")
        }
        names.push_str(v.name)
        if v.payload.len() > 0 {
            names.push_str("({v.payload[0].text})")
        }
        if v.fields.len() > 0 {
            names.push_str(#" { "#)
            for i in 0..v.fields.len() {
                if i > 0 {
                    names.push_str(", ")
                }
                names.push_str("{v.fields[i].name}: {v.fields[i].ty.text}")
            }
            names.push_str(#" }"#)
        }
    }
    var g = Generated.new()
    // The code holds a raw string itself, so this one takes two `#`s.
    g.add(##"
        fn ##{decl.name.to_lower_root()}_variants() -> String {
            return #"##{names}"#
        }
        "##)
    return g
}

/// A version of the function that says it's called.
@attribute
pub fn logged(decl: FnDecl) -> Generated {
    var params = String()
    var args = String()
    for p in decl.params {
        if not params.is_empty() {
            params.push_str(", ")
            args.push_str(", ")
        }
        params.push_str("{p.name}: {p.ty.text}")
        args.push_str(p.name)
    }
    let result = if decl.result.kind == TypeKind.Tuple { String() } else { " -> {decl.result.text}" }
    var g = Generated.new()
    g.add(#"
        fn #{decl.name}_logged(#{params})#{result} {
            println("#{decl.name}(#{params})#{result}")
            return #{decl.name}(#{args})
        }
        "#)
    return g
}
```

Everything is as the source writes it. Types, defaults and values are text, and nothing is resolved: a field of type `VarInt` says `VarInt`, whatever that names.

## Declarations

| Type | Fields |
| --- | --- |
| `StructDecl` | `name`, `is_pub`, `generics`, the names of its generic parameters, `lengths`, those of them that are lengths, `fields: List<Field>`, `doc` |
| `EnumDecl` | `name`, `is_pub`, `generics`, `lengths`, `variants: List<Variant>`, `repr`, such as `"u8"` for `enum Flag: u8` or `""`, `doc` |
| `FnDecl` | `name`, `is_pub`, `is_unsafe`, `generics`, `lengths`, `params: List<Param>`, `result: TypeRef`, `error: TypeRef`, `can_fail`, `doc` |

`Decl` is an enum of the three, `Decl.Struct(StructDecl)`, `Decl.Enum(EnumDecl)` and `Decl.Fn(FnDecl)`. An attribute whose first parameter is a `Decl` goes on any of them, matches on which it got, and refuses a kind it isn't for:

```calx
// file: main.calx
import gen.{named}

@named
struct Point {
    x: i32
}

@named
enum Shape {
    Dot
}

fn main() {
    println(point_named())    // out: the struct Point
    println(shape_named())    // out: the enum Shape
}

// file: gen.calx
import std.meta.{Decl, Generated}

/// A function that says what it's on.
@attribute
pub fn named(decl: Decl) -> Generated ! String {
    let (name, what) = match decl {
        Decl.Struct(s) => (s.name.copy(), "struct"),
        Decl.Enum(e) => (e.name.copy(), "enum"),
        Decl.Fn(_) => fail "`@named` is for a struct or an enum",
    }
    var g = Generated.new()
    g.add(#"
        fn #{name.to_lower_root()}_named() -> String {
            return "the #{what} #{name}"
        }
        "#)
    return g
}
```

`doc` is the declaration's `///` lines, joined with newlines, without the slashes and the space after them.

`generics` names every generic parameter, types and lengths, in order, and `lengths` names those that are [lengths](../reference/generics.md#lengths), `const N: usize` (CLX-326). `decl.generic_params()` writes them as an `impl` or a function declares them, `<T, const N: usize>`, and `decl.generic_args()` as the type's arguments, `<T, N>`. Both are `""` for a declaration that isn't generic, so `"impl{decl.generic_params()} Show for {decl.name}{decl.generic_args()}"` fits either.

| Type | Fields |
| --- | --- |
| `Field` | `name`, `ty: TypeRef`, `is_pub`, `default`, its default value as written or `""`, `attributes: List<AttributeUse>`, `doc` |
| `Variant` | `name`, `payload: List<TypeRef>`, the types of `Circle(f64)`, `fields: List<Field>`, the fields of `Rect { w: f64, h: f64 }`, `value`, such as `"1"` for `OnGround = 1` or `""`, `doc` |
| `Param` | `name`, `mode: Mode`, `is_self`, `ty: TypeRef`, `default`, its [default value](../reference/functions.md#default-values) as written or `""` |
| `AttributeUse` | `name`, `args: List<String>`, each argument as written, such as `255` or `"hp"` |

- `Mode` is `Read`, `Mut` or `Own`.
- A function that returns nothing has a `result` of kind `Tuple`, with no `args`. One that can't fail has an `error` like that too.
- A bare `self` parameter has `is_self` set and a type of kind `SelfType`. `self: Point` has the type as written.
- `AttributeUse` holds the attributes on a field that the declaration's attribute lists as the ones it reads ([attributes on fields](../reference/attributes.md#attributes-on-fields)).

## Types

A `TypeRef` is a type as it's written:

| Field | Holds |
| --- | --- |
| `kind: TypeKind` | Which kind of type it is |
| `text` | The whole type: `List<VarInt>` |
| `name` | A named type's name, such as `List` or `std.c.int`, or a `dyn` type's interface |
| `args: List<TypeRef>` | The types inside it |
| `len` | An array's length, or a `Length`, as written |

| `TypeKind` | Written | Has |
| --- | --- | --- |
| `Named` | `i32`, `Point`, `List<T>` | `name`, and `args` when it has any |
| `Optional` | `T?` | `args[0]` |
| `Array` | `[T; N]` | `args[0]` and `len` |
| `Tuple` | `(A, B)` and `()` | `args` |
| `Function` | `fn(A, B) -> R` | The parameters as `args`. The rest is in `text` |
| `Pointer` | `*T` and `*const T` | `args[0]` |
| `Dyn` | `dyn Shape` | `name` |
| `SelfType` | `Self` | Nothing |
| `Length` | `8` in `Grid<8>`, a length given for a length parameter | `len`, and `name`, as written |

## Generated

| Item | Does |
| --- | --- |
| `Generated.new()` | No code yet |
| `g.add(code: own String)` | Adds one or more items, written as Calx: functions, `impl`s, structs, enums, constants and imports |
| `g.require_use(name: own String, message: own String)` | Asks for `name`, a type, function or constant the code adds, to be named somewhere else in the program: a field's type, a call, a value. When nothing outside the code this use generated names it, the build fails with `message`, at the attribute's use |

The compiler adds the items to the declaration's module and checks them with the rest ([the code it generates](../reference/attributes.md#the-code-it-generates)).

`require_use` is for a part that does nothing until something lists it, such as a handler a plugin's struct has to name. A name in the code the same use generated doesn't count, and one anywhere else does, in code written by hand or generated by another use. The program is checked whole, from its root file, so `calx check` of a module that isn't the root sees only that module and what it imports, and reports a missing use that a module it doesn't import would give.

## The rest

`Request`, `answer` and `refuse` are for the program the compiler builds to run a program's attributes: it reads the declarations from its standard input with `Request`, and gives each use its answer. An attribute doesn't need them.
