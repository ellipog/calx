---
title: std.bounded
description: A list and a deque with room for a fixed number of items, which give back the item past it instead of growing.
---

# `std.bounded`

A [list](../reference/lists.md) and a [deque](../reference/deques.md) with room for a fixed number of items, which give back the item past it instead of growing.

```calx
import std.bounded.{BoundedDeque, BoundedList}

fn main() {
    var waiting = BoundedList<String>.new(2)
    _ = waiting.push(String("first"))
    _ = waiting.push(String("second"))
    if let back = waiting.push(String("third")) {
        println("no room for {back}")    // out: no room for third
    }

    // The last three of what there was.
    var recent = BoundedDeque<i32>.new(3)
    for i in 1..=5 {
        _ = recent.push_over(i * i)
    }
    recent.each(|x| println("{x}"))
    // out: 9
    // out: 16
    // out: 25
}
```

Their memory is made once, by `new`, and nothing after that allocates. So they're for code that can't be late, such as a callback of the system's, and wherever something from outside could otherwise make a program use more and more memory. To pass items from one thread to another, use a [ring](ring.md).

| Item | Does |
| --- | --- |
| `BoundedList<T>.new(capacity)` | An empty list with room for `capacity` items |
| `xs.push(value) -> T?` | Adds it at the end, or gives it back when there's no room |
| `xs.pop()`, `xs.remove(i)`, `xs.swap_remove(i)` | As a [list's](../reference/lists.md#methods) |
| `xs[i]`, `xs[i] = value` | The item at `i`, for a `Copy` type |
| `BoundedDeque<T>.new(capacity)` | An empty deque with room for `capacity` items |
| `d.push_last(value) -> T?`, `d.push_first(value) -> T?` | Adds it at that end, or gives it back when there's no room |
| `d.push_over(value) -> T?` | Adds it at the end, and when there's no room takes the first item out and gives it |
| `d.pop_first()`, `d.pop_last()` | As a [deque's](../reference/deques.md#methods) |
| `d[i]` | The item at `i` from the first, for a `Copy` type |
| `each(f)` | Calls `f` on each item in order, of any type |
| `len()`, `is_empty()`, `is_full()`, `capacity()`, `clear()` | On both |
| `a == b`, `"{a}"`, `a.copy()` | By their items, in order, whatever each has room for. A copy has room for as many |

A function under [`@no_alloc` or `@realtime`](../reference/contracts.md) can add to them, which it can't to a list or a deque, since those grow when they're full:

```calx
import std.bounded.{BoundedDeque}

@realtime
fn note_level(recent: mut BoundedDeque<f32>, level: f32) {
    _ = recent.push_over(level)
}

fn main() {
    var recent = BoundedDeque<f32>.new(2)
    note_level(mut recent, 0.25)
    note_level(mut recent, 0.5)
    note_level(mut recent, 0.75)
    println("{recent}")    // out: [0.5, 0.75]
}
```

`T` can be any type. An item that comes back is whole, so nothing is lost unless the caller drops it, as `_ = xs.push(x)` does. Freeing an item that owns memory frees that memory, so code that must not allocate or free holds types that own none.

Each item has a slot, which also says whether there's one in it. For a small type that takes some memory: an `i32` has 8 bytes here and 4 in a list.

`std.bounded` is written in Calx: [std/bounded.calx](../../std/bounded.calx).
