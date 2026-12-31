---
title: Fewer allocations and copies
description: What the compiler does so that code allocates and copies less, the generated C for each change and their combined effect on program size, build time and memory, and what was left out.
---

# Fewer allocations and copies: what was done and what it costs

Four things the compiler does so that ordinary code asks for less memory and copies less, and one, from before them, that keeps clang from getting raw pointers wrong. The counts are of what the C has and of what a program does, so they don't depend on how fast a computer is.

To measure three of them one by one, a copy of the compiler was given an environment variable that switches off any of them: literals that stay, memory kept between turns, and values made where they go. That variable isn't in Calx, where all are always on.

They're done only where the compiler can show that safe code does the same without them, and everything is dropped when it was. The [tests](#the-tests) hold each to that. `unsafe` code can look closer, so the pointers it takes are counted too, as below. A panic that [`isolate`](../std/panic.md) catches leaves what was allocated, as before, and that now includes the memory waiting for the next turn of each loop it was in, up to 16 KiB for each list or `String`.

## A list literal that stays

`let xs = [a, b, a + b]` makes a list. When it isn't changed, moved, given away or borrowed for longer than it's there, its elements are in the function's own frame, and nothing is allocated. What's over 256 bytes is allocated as before, unless it holds only constants, which are in the program itself. That's for all of a function's literals together, in the order they're written, and the rest are allocated. So a call takes up to 256 bytes more of the stack than before, and a small function that calls itself can go less deep.

## Memory kept between turns

A list or a `String` made in a loop, filled and dropped each turn keeps its memory for the next turn's, up to 16 KiB. What it held is dropped at the end of the turn as always. The memory is given back when the loop ends, whichever way it does. The body of a `parallel for` keeps none, since its turns are on several threads.

A new list has a capacity of 0 and gives a null pointer. So the memory isn't kept where the `capacity` or the pointer is asked for, in the loop or in a function the list or text is given to, or where the compiler can't tell what a function does with it.

## Slices and bytes that are only looked at

`f(xs[a..b])` and `f(s.to_bytes())`, where `f` only looks at the list, are given the elements where they are, with no copy, when nothing in the call can change them. In a function that makes a pointer with `as_mut_ptr`, `addr_of(mut ...)` or `to_ptr`, `f(xs[a..b])` is a copy, as `f` could write through the pointer. A pointer from elsewhere isn't seen: `unsafe` code doesn't write through one to a list that a function is looking at, whether it was given all of it or a part ([pointers to places](../reference/unsafe.md#pointers-to-places)).

## Values made where they go

In a release build, a value over 64 bytes that a branch of an `if` or a `match` makes is written straight where it's going, with no copy at the branch's end. clang does that by itself for what fits in registers and seldom for more. A debug build copies, so a debugger shows each variable by its own name.

## What they do

The same four functions, called once each, counted by [`std.probe`](../std/probe.md):

| Code | Before | Now |
| --- | --- | --- |
| A literal of three numbers, passed to a function that adds them up | 1 allocation | 0 |
| 100 turns that each fill a list with 20 numbers | 400 allocations, 100 frees | 4 and 1 |
| 100 turns that each write 20 numbers in a `String` | 400 allocations, 100 frees | 4 and 1 |
| `let x = if c { var a = make(n); a.n = 5; a } else { make(1) }` of 512 bytes | a `memcpy` of it | none |

## What they cost

These measurements came from the development compiler before the runtime was split into separate files, and before a function's literals had a limit together. They cover 604 single-file programs in `tests`, `examples` and `tools` in release mode. Each row disables the listed changes and leaves the others on.

| Switched off | Bytes of C | Calls that allocate | Programs whose C changes |
| --- | --- | --- | --- |
| Nothing | 379,244,121 | 14,577 | |
| Literals that stay | 379,397,750 | 17,601 | 391 |
| Memory kept between turns | 378,995,308 | 14,577 | 222 |
| Values made where they go | 379,248,581 | 14,577 | 33 |
| All three | 379,153,013 | 17,601 | 476 |

So with all three the C is 0.02% longer. The most any program gains is 11%, a small one that's mostly loops that make lists, and the most any loses is 10%.

| | All three off | On |
| --- | --- | --- |
| 100 programs, together | 23,560,192 bytes | 23,549,440 bytes |
| The test runner, built from nothing: processor time, three builds | 21.0 to 26.5 s | 21.3 to 24.0 s |
| The most memory any process of that build takes | 548 to 556 MiB | 556 to 560 MiB |

The builds alternated on a busy computer. The spread of about five seconds leaves the effect on build time uncertain. The build measurements cover all three changes together. The build time for each change on its own is still unknown.

### Each change on its own

A separate development build used `CALX_WITHOUT` to turn off one change at a time. The table gives totals in bytes for 200 release programs. The range is the change in machine code per program against the first row. The last column shows peak memory in MiB for one compiler process building `tests/run.calx` three times.

| Setting | Machine code | Whole files | Programs changed | Range | Peak MiB |
| --- | ---: | ---: | ---: | ---: | --- |
| Default | 26,237,280 | 35,872,256 | 0 | 0 | 557, 553, 561 |
| Without stays | 26,304,496 | 35,933,184 | 94 | -0.4% to +5.7% | 561, 553, 557 |
| Without keeps | 26,225,344 | 35,860,992 | 39 | -0.7% to +0.2% | 549, 557, 553 |
| Without places | 26,237,120 | 35,872,256 | 3 | -0.1% to 0 | 557, 569, 557 |
| Without any (raw pointer aliasing) | 26,237,072 | 35,872,256 | 5 | -0.7% to +0.1% | 561, 561, 553 |
| Without all four | 26,292,336 | 35,919,872 | 115 | -0.7% to +5.7% | 557, 557, 553 |

These runs did not measure build time or program speed. Disabling raw pointer aliasing can change results. Use that switch only for comparisons.

## Raw pointers of another type

C lets a compiler take it that a `float*` and an `int*` never point at the same memory, and clang does so on Linux, macOS and Windows with the toolchain Calx carries. Code with `unsafe` may write a `u32` and read it back as an `f32`. In a release build it could read what was there before: of the eight cases in [one_address_two_types.calx](../../tests/unsafe/one_address_two_types.calx), five were wrong.

So every read and write through a raw pointer says that it may be of anything. Switching that rule off for all of clang's work, with `-fno-strict-aliasing`, was the other way, and would have cost ordinary lists, where Calx knows that two types never share memory. Of the functions in std, five come out differently: `i16_to_f32` with 139 instructions for 91, `f32_to_i16` with 153 for 145, and three in `std.decimal`. No loop stopped being a vector loop.

## Not done

- **Other lists on the stack.** A literal's length is there to see. For a list that grows, the pass would have to follow each `push`.
- **A `Box` on the stack**, when it never leaves its function.
- **More than 16 KiB kept.** A loop that once made a large list would hold that much until it ends.
- **Memory kept between calls of a function.** It would have to live in the thread, and stay when the function is done.

## The tests

- [literals_that_stay.calx](../../tests/lists/literals_that_stay.calx) and [kept_memory.calx](../../tests/lists/kept_memory.calx) count allocations and drops, on every way out of a loop.
- [literal_frames.calx](../../tests/lists/literal_frames.calx) measures the stack a function with many literals takes.
- [slice_views.calx](../../tests/lists/slice_views.calx) tells views of a list from copies.
- [memory_seen.calx](../../tests/lists/memory_seen.calx) has `unsafe` code look at all of these through pointers.
- [memory_rebuilt.calx](../../tests/lists/memory_rebuilt.calx) checks that an incremental build keeps the same memory as a whole one.
- [made_in_place.calx](../../tests/ownership/made_in_place.calx) reads clang's code for the copies, and [random_places.calx](../../tests/ownership/random_places.calx) writes blocks, `if`s and `match`es at random and checks which value comes out, and when the others are dropped, in debug and in release.
- [one_address_two_types.calx](../../tests/unsafe/one_address_two_types.calx) reads one address as two types.
