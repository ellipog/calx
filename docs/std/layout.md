---
title: std.layout
description: Tables of structs laid out as rows, columns or blocks, with seldom-read fields kept apart, and cells that keep each thread's writes off the others' cache lines.
---

# `std.layout`

A `List<Body>` holds each body whole, one after another. A loop that moves a million of them reads two fields of each and brings the rest into the cache with them. Lists of fields, one for each, are what that loop wants, and what vector code wants, but keeping six lists in step by hand is where mistakes come from.

`@table` writes that code: a type that holds many of a struct in the layout it's given, with the same methods for each layout. The struct itself stays as it is, and so does every list of it. Nothing changes its layout unless a program asks, so a program picks one in one place, measures, and picks another.

```calx
import std.layout.{Layout, table}

@table(Layout.Columns)
struct Body {
    x: f32
    y: f32
    vx: f32
    vy: f32
    @rare
    made_at: u64
}

fn main() {
    var bodies = BodyTable.new()
    for i in 0..5 {
        bodies.push(Body { x: f32(i16.wrap(i)), y: 0.0, vx: 0.5, vy: 1.0, made_at: 100 })
    }

    // Each field is a list, `rare` ones aside, so the loop reads only what it needs.
    for i in 0usize..bodies.x.len() {
        bodies.x[i] += bodies.vx[i]
        bodies.y[i] += bodies.vy[i]
    }
    println("{bodies.x}")    // out: [0.5, 1.5, 2.5, 3.5, 4.5]

    // A row is a `Body` again wherever one is wanted.
    let b = bodies.get(2)
    println("{b.x} {b.y} {b.made_at}")    // out: 2.5 1.0 100
    _ = bodies.swap_remove(0)
    println("{bodies.len()} {bodies.x_at(0)}")    // out: 4 4.5
}
```

## The table

`@table(layout: Layout = Layout.Columns, lanes: usize = 8)` goes on a struct whose fields are all `Copy`. For `Body` it writes `BodyTable`, as visible as the struct is:

| Layout | Holds | For |
| --- | --- | --- |
| `Layout.Rows` | `rows`, a list of whole structs | Code that reads most fields of one row at a time, or rows in no order |
| `Layout.Columns` | A list for each field, named as the field is | Loops that read a few fields of every row, which clang makes vector code of, and the loops of [`std.kernels`](kernels.md) |
| `Layout.Blocks` | `blocks`, a list of `BodyBlock`, each with an array of `lanes` values for each field: row `i` is lane `i % lanes` of block `i / lanes`. The lanes of the last block past `t.len()` hold old values, so a loop that adds up whole blocks leaves those out | Both at once: each field's values are beside each other for vector code, and a row's are near each other in memory |

| Method | Does |
| --- | --- |
| `BodyTable.new()`, `BodyTable.from_rows(rows: List<Body>)`, `t.to_rows() -> List<Body>` | An empty table, one with a list's rows, and a list of its rows |
| `t.len()`, `t.is_empty()`, `t.reserve(more)`, `t.clear()` | As a list's |
| `t.push(row: Body)`, `t.get(i) -> Body`, `t.set(i, row: Body)`, `t.swap_remove(i) -> Body` | A whole row, put in or taken out. `swap_remove` puts the last row in the place of the one it takes |
| `t.x_at(i)`, `t.set_x_at(i, x)` | One field of a row, for each field |

A row's number that's past the end panics, as an index does, at the call.

- **`@rare` fields are kept apart**, in `t.rare`, a list of `BodyRare`, whatever the layout. Mark what the busy loops don't read, such as names' numbers, times and settings, and those loops bring none of it into the cache.
- **The lists are the program's.** They're plain fields, so a loop, a kernel or a `parallel for` takes them as any list. Code that changes the length of one must change them all, which is what the methods are for.
- **What it refuses** is an error that says why: a generic struct, a field that owns memory or is a pointer, one named as something the table has, such as `len`, or `x_at` beside a field `x`, a struct with nothing but `@rare` fields, and `lanes` for another layout or outside 2 to 1024.
- [`calx expand`](../reference/attributes.md) shows the code it writes.

## Cells for threads

Processors share memory a cache line at a time, so two threads that each write a counter of their own slow each other down when the two are on one line (false sharing). `Padded<T>` is a value with 128 empty bytes after it. In a list of them no two values are on one line, wherever the list starts, on processors whose lines are 64 bytes and on those that take them in pairs or have 128.

```calx
import std.layout.{Padded}

fn main() {
    var cells = List<Padded<i64>>()
    for _ in 0..4 {
        cells.push(Padded.new(0i64))
    }
    parallel for c in 0usize..4 {
        for i in 0i64..1000 {
            cells[c].value += i
        }
    }
    println("{cells[3].value}")    // out: 499500
}
```

It costs 128 bytes a value, so it's for a few cells that are written often. [`std.blocks`](blocks.md) and [`std.observe`](observe.md) use it for theirs.

`std.layout` is a Calx module: [std/layout.calx](../../std/layout.calx).
