---
title: Ownership
description: Copy and owning values, moves, views, partial moves, patterns that take a value apart, when values are freed, and the C it all compiles to.
---

# Ownership

Every value has one owner: a variable, a parameter taken with `own`, a field, or an element of a list. A value that owns memory, such as a `String` or a `List`, is freed when its owner ends. There's no garbage collector and no reference counting, and the compiler works out where each value is freed, so a program can't leak, free a value twice, or use one after it's freed.

```calx
fn shout(s: String) -> String {
    return "{s}!"
}

fn main() {
    let a = String("hello")
    let b = a                 // `a` moves into `b`
    println(shout(b))         // out: hello!
    let n = 5
    let m = n                 // numbers are `Copy`, so `n` keeps its value
    println("{n} {m}")        // out: 5 5
}                             // `b` is freed here
```

## `Copy` values and owning values

A type is `Copy` when its values own no memory. Copying one copies its bytes, and both copies can be used.

- `Copy`: the integers, floats, `bool`, `char`, `rune` and `str`, enums without data, and arrays, tuples, optionals, structs and enums whose parts are all `Copy`.
- Owning: `String`, `List<T>`, `Deque<T>`, the maps and sets, and anything that holds one.
- A generic parameter is `Copy` only with the bound `T: Copy` ([generics](generics.md#values-of-type-t)).

Nothing marks a type `Copy`: it follows from what the type holds. A struct that gains a `String` field stops being `Copy`, and the compiler then checks every use of it as an owning value.

### Handles

A struct marked `@handle` stands for something of the system's, such as an open file, kept as a number the system gave. It's never `Copy`, whatever it holds, so using it moves it, and `.copy()` on it, or on anything that holds one, is an error: a copy would be a second struct for one open file, and closing both would close the file twice, or, once the system gave the number to another file, close that one. [`std.fs`'s `File`](../std/fs.md#files-kept-open) and `FileLock` are handles.

```calx
@handle
struct Door {
    id: i64
}

impl Door {
    fn close(own self) -> i64 {
        return self.id
    }
}

fn main() {
    let d = Door { id: 7 }
    let moved = d          // `d` moves, though all it holds is an `i64`
    println("{moved.close()}")    // out: 7
}
```

A handle can also have a `drop`, `fn drop(mut self)`, which runs once wherever the value ends, as Rust's `Drop` does: at the end of its scope, when its variable gets another value, in a list that's freed, or in the function it moved to. A struct that owns what a C library gave, such as a player's handle, frees it there ([owning what C gave](unsafe.md#owning-what-c-gave)).

## Moves

An owning value moves when it's given a new owner:

- assigned to a variable or a field: `let b = a`, `p.name = s`
- passed to an `own` parameter
- returned
- put in a struct, tuple, list, optional or variant: `Pair { a: s }`, `some(s)`, `xs.push(s)`

After a move, the variable it was in can't be used, until it's assigned a new value:

```calx
fn main() {
    let a = String("x")
    let b = a
    println("{a} {b}")    // error: `a` was moved, so it can't be used here
}
```

A value moved on only some paths, such as inside an `if`, might be gone afterwards, so it can't be used after either. It's freed at the end of its scope only if it's still there.

A move inside a loop is an error unless the variable gets a new value before the loop comes around, since the next pass would find it gone.

`x.copy()` makes a copy that owns memory of its own, for when both are needed. It's a visible cost, and `.copy()` on a `Copy` value is an error, since a plain use already copies it.

## Views

A function's parameters are views of the caller's values, unless they're `own` ([functions](functions.md#parameter-modes)). A view can be read and passed on, but not moved: the value belongs to the caller.

| Name | Is | Can be moved |
| --- | --- | --- |
| `x: T` | A read-only view of the caller's value | No |
| `x: mut T` | A view through which the caller's value changes | No |
| `x: own T` | The value itself, which the function now owns | Yes |
| `for x in xs` | A view of each element in turn | No |
| A name a pattern binds without taking its value apart | A view into the value matched | No |

```calx
fn count(words: List<String>) -> usize {
    return words.len()
}

fn with_extra(words: own List<String>, extra: String) -> List<String> {
    var all = words
    all.push(extra.copy())
    return all
}

fn main() {
    let ws: List<String> = ["a", "b"]
    println("{count(ws)}")                  // out: 2
    let more = with_extra(ws, String("c"))  // `ws` moves into `with_extra`
    println("{more}")                       // out: [a, b, c]
}
```

Views can't be stored or returned, so the compiler never needs lifetimes: it checks each function on its own.

## Moving fields

A field of a variable that owns its value can be moved out on its own. The variable's other fields can still be used, and the variable as a whole can't, until the field gets a value again:

```calx
struct Player {
    name: String
    title: String
    level: i32
}

fn main() {
    var p = Player { name: "Steve", title: "Builder", level: 3 }
    let name = p.name                        // moves the field out
    println("{name} {p.title} {p.level}")    // out: Steve Builder 3
    p.name = "Alex"                          // `p` is whole again
    let q = p
    println(q.name)                          // out: Alex
}
```

- That's for fields moved on their own. After the variable as a whole has moved, as with `let q = p`, giving a field a value is an error, and only a new value for all of `p` brings it back.
- A field of a view can't be moved, since the caller still owns it. Move a copy: `p.name.copy()`, or, if it's optional, take it: `p.title.take()` ([optionals](optionals.md#taking-the-value-out)). Out of any other field the value moves when another takes its place: `replace(mut p.name, String())` ([std.memory](../std/memory.md#swapping-values)).
- An element of a list or array can't be moved out by indexing, since the list would be left with a hole. Take it out with `remove`, `swap_remove` or `pop` ([lists](lists.md)), `take()` it if it's optional, or move a copy.
- A field of a new value, as in `make_player().name`, moves out, and the rest of the value is freed at once.

## Patterns

A `match` arm, `if let` or `let` with a pattern either looks at its value or takes it apart:

- It **takes the value apart** when one of the names it binds that owns memory is moved somewhere, has a field moved out of it, or is bound with `var`. Its names then own their parts, and the rest of the value is freed. The value counts as moved.
- Otherwise it **looks**: its names are views into the value. While they're in use, the value can't be changed or moved. In a guard, `pattern if cond`, the names are always views, and none of them can be moved, since the arm isn't chosen yet.
- `match mut` and `if let ... = mut` **change** it: its names are `mut` views of its parts, through which the arm changes them where they are ([changing the parts in place](patterns.md#changing-the-parts-in-place)).

```calx
enum Msg {
    Chat(String)
    Kick { reason: String, ban: bool }
}

fn log(m: Msg) {
    match m {
        Chat(text) => println("chat: {text}"),
        Kick { reason, ban } => println("kick: {reason} {ban}"),
    }
}

fn reason_of(m: own Msg) -> String {
    return match m {
        Chat(text) => text,
        Kick { reason: r, .. } => r,
    }
}

fn main() {
    let m = Msg.Kick { reason: "spam", ban: true }
    log(m)                    // out: kick: spam true
    println(reason_of(m))     // out: spam
    log(Msg.Chat("hi"))       // out: chat: hi
}
```

A pattern can only take apart a value it owns. In `log`, `m` is a view, so moving `text` out would be an error. A `let` takes apart a variable it's given whole, or a new value, but not a part of one, such as a field: a `var` it binds there would be a view that changes, so that's an error too. Take the value out, or change a copy:

```calx
struct Slot {
    item: String?
}

fn main() {
    var slot = Slot { item: some(String("pick")) }
    var item = slot.item.take() else return    // `slot.item` alone is an error
    item.push_str("axe")
    println(item)                              // out: pickaxe
    println("{slot.item == none}")             // out: true
}
```

## When values are freed

- At the end of the block that owns them, in reverse order of declaration.
- On `return`, `break` and `continue`, for everything the jump leaves.
- When a variable or field is assigned: the old value is freed once the new one is worked out, so the new value can read the old.
- At once, for a new value discarded with `_ = f()`.
- A new value that's only looked at, such as `make().len()` or a `String` passed to a view parameter, lives until the end of its statement. For an `if` or `while` condition, that's the end of the condition.

```calx
fn greeting(name: str) -> String {
    return "hello, {name}"
}

fn main() {
    println("{greeting("Ann").len()}")    // out: 10
    if greeting("Bo") == "hello, Bo" {    // freed before the block runs
        println("same")                   // out: same
    }
}
```

## Errors

Ownership is checked after everything else, so these errors appear once a program has no others:

- Using a value after it moved, or after it might have moved.
- Moving a value inside a loop that doesn't give it a new value before the next pass.
- Moving a view: a parameter that isn't `own`, a loop's element, or a name a pattern binds into a value it doesn't own.
- Moving an element out of a list or array, or a field out of a view.
- Using a variable whole while one of its fields is moved out.
- Binding a `var` with a pattern from a part of a value, which a pattern can't take apart.
- Changing or moving a value while a pattern's names are views into it, or while a `for` loop goes over it, what holds it or what's in it ([looping over a field](control-flow.md#looping-over-a-field)), or looks at it on each pass, as at the text a `split` looks for. A closure that changes it counts as a change where the closure is given to a function.
- Changing or moving what a `match` looks at in a guard, since the arms after it look at it too. What a guard moves away otherwise might be gone for the arms after it.
- Moving a value after an earlier argument of the same call that's a view of it, or of a part of it ([evaluation order](functions.md#evaluation-order)).

Each error says what to write instead: `own`, `.copy()`, `remove`, or the bound `Copy`.

## In C

Ownership costs nothing at run time:

- A move copies the value's bytes, and nothing frees the old place, since the compiler knows it's empty. There are no flags to say whether a value is still there.
- A release build writes a value of over 64 bytes that `let x = if ..` or `let x = match ..` chooses straight into `x`, in each branch, and makes the branch's own variable there too when that's what the branch gives.
- Each owning type gets a `static inline` C function that frees it, `cx_drop_T`, and one that copies it, `cx_copy_T`. The compiler calls them where values are freed and copied.
- A variable that might have moved by the end of its scope is zeroed where it moves, and freeing a zeroed value does nothing. So is a field that's moved out.
- A new value that's only looked at is a temporary declared before its statement, given its value inside it, and freed after it.

Every free gives the size of the block, which the compiler always knows: a list frees `cap` elements, a `String` `cap` bytes, and a table what its mask gives. So blocks have no header, and freeing a small one is a push onto a list. The allocator, in [runtime/calx_alloc.c](../../runtime/calx_alloc.c) (D95):

- Cuts blocks of up to 32 KiB in 41 sizes: steps of 16 bytes up to 128 and one of 24, then four for each doubling. Each thread keeps a list of free blocks of each size, and takes and gives them with no lock. A thread that frees more than it takes passes its blocks on in batches of about 64 KiB, and a thread that runs out takes one batch, so the blocks one thread frees go back to all the threads that allocate, not to the first that runs out.
- Gets bigger blocks from the system, and keeps one that's freed, up to 256 MiB in all, for the next block of its size or a little smaller: a new block takes a kept one up to three sizes bigger, at most three-quarters bigger, since memory the program holds already costs nothing more, where a new block adds to it. A table or list that grows and is freed every tick reuses the same memory, without the page faults that getting it from the system again would cost.
- Gives back the pages of a kept block that nothing takes for 100 ms, keeping its addresses, and takes them again when the block is next taken. A block freed in one tick and taken in the next keeps its pages, and one an earlier part of the program left, at a size nothing asks for now, stops counting as memory the program holds. With both, the hash map benchmark's most memory held fell from 281 MB to about 240 on Windows, in the same time (CLX-318).
- Grows a big block into a kept one up to 16 times its size, whose pages are there already, and keeps the one it grew out of. With none kept, the block grows where it is, without a copy: on Linux by moving its pages, unless part of it has other flags, such as 2 MiB pages, and on Windows into the room it reserved when it last moved. So a string built and dropped over and over goes round the same few blocks, and holds about what it needs, where keeping each block it grew out of held twice that (CLX-264). One that still has its size 100 ms later gives back what is past it, when it has a MiB or more to spare, the next time the program gets or frees a big block.

Debug builds use `malloc` instead, with each block's size in front of it. A block freed twice, or with a size it wasn't allocated with, stops the program with status 102, and so does a program that ends with blocks still allocated, reported on standard error. With `CALX_LEAKS=1`, the report also says where each block was allocated ([build modes](command.md#build-modes)). Since the compiler frees every value exactly once, each of these is a bug in Calx, and the test suite runs every test this way. Builds with AddressSanitizer use `malloc` too, so it sees every block.

For temporary lists that are all freed at once, such as a tick's, an [arena](arenas.md) is faster still: a list takes its memory from the arena's chunk, and resetting the arena frees them all. A type that holds itself does it through a [`Box<T>`](boxes.md). Data that many owners or threads read, without a copy each, is a [`Shared<T>`](shared.md).
