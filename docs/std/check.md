---
title: std.check
description: Tests that hold for many made-up inputs, with failing ones made small, a seed and a command to run them again, and tests made of steps.
---

# `std.check`

Tests a rule with inputs it makes up, rather than a few written by hand, as Hypothesis does for Python and proptest for Rust. When one fails, it's made as small as it can be, then printed with the command that runs it again.

```calx
import std.check.{property}

fn halves(xs: List<i32>) -> (List<i32>, List<i32>) {
    let middle = xs.len() / 2
    return (xs[..middle].copy(), xs[middle..].copy())
}

@property
fn halves_make_the_whole(xs: List<i32>) -> bool {
    let (a, b) = halves(xs)
    return a.len() + b.len() == xs.len() and a.len() <= b.len()
}

fn main() {
    println("{halves_make_the_whole([1, 2, 3])}")    // out: true
}
```

`@property` writes a `@test` named `halves_make_the_whole_holds`, which calls the function with 100 inputs. It fails if the function panics, gives `false`, or gives an error. `@property(inputs: 1000)` tries more. A failure looks like this:

```console
$ calx test shapes.calx
FAIL  few_sides_holds: exit status 101
    few_sides_holds fails after 9 inputs that held:
        s = Shape.Named { name: "", sides: [0, 0, 0] }, _other = none
      `few_sides` is false
      to run it again: calx test shapes.calx few_sides_holds --replay 1-33xmq50j8ky3r-2.0.1.0.1.0.1.0.0.0
```

The inputs follow from a seed made from the test's name, so a test that passes keeps passing until the code changes. [`calx test`](../reference/command.md#testing) takes `--seed N` for others, `--seed random` for others each time, `--inputs N` for more, `--replay` for one, and `--save` to keep what fails in `shapes.cases`, whose inputs are tried first from then on.

## Making inputs

Numbers, `bool`, `char`, `rune`, `String` and lists of them can be made as they are. `@arbitrary` does the same for a struct or an enum whose every value is right. The parameters of a `@property`, and the fields of an `@arbitrary` type, can be optionals, tuples, sets and maps too. A type that holds itself, such as a tree, needs a variant that doesn't, and its values stay small enough to read. `@arbitrary` doesn't take a generic type, or an array of more than 256. For a type that has rules of its own, write a function that takes a `Source`:

```calx
import std.check.{Source, check}

struct Range {
    from: i64
    to: i64
}

fn range(s: mut Source) -> Range {
    let from = s.int(-1000, 1000)
    // This one depends on the one before.
    return Range { from: from, to: s.int(from, 1000) }
}

fn main() {
    check(range, |r| assert(r.from <= r.to))
    println("held")    // out: held
}
```

| Item | Does |
| --- | --- |
| `check(make, holds, inputs: 100)` | Tests that `holds` doesn't panic for what `make` makes |
| `check_any(\|x: T\| ..., inputs: 100)` | The same for a type that has `Arbitrary` |
| `check_written(make, holds, written, inputs: 100)` | The same for one that has no `Display`, with a function that writes it |
| `find(make, holds, inputs: 1000, seed: 1) -> T?` | The smallest input found that `holds` panics for. It prints nothing and fails nothing |
| `same(got, expected)` | Panics unless the two are equal, and says what both are |
| `assume(fits)` | Passes over an input unless `fits`. When more than five in six are passed over, the test fails, since it tests little |
| `any<T>` | The function that makes any value of `T`, as in `s.list(0, 10, any<i32>)` |

A `Source` answers `int(lo, hi)`, `uint(lo, hi)`, `index(lo, hi)`, `bool()`, `pick(n)`, `variant(n, ends)`, `float()`, `float_in(lo, hi)`, `rune()`, `text(lo, hi)`, `bytes(lo, hi)`, `list(lo, hi, item)`, `maybe(item)` and `one_of(items)`. Both ends are included. The ends of a range, zero, and values next to powers of two come up far more often than chance would have it.

It writes each answer down as a number, and a smaller input is one made from fewer or smaller numbers. So whatever a function makes can be made smaller without the function doing anything for it, and it always follows the function's own rules. While it's made smaller, the panic has to stay at the same place, and an error has to stay the same but for its numbers and what it quotes, so one mistake doesn't turn into another. It stops after 4,000 tries or 20 seconds, so a slow test may end with a larger input than it could.

Three more things fail a test, and it says which it was: a function that makes inputs and panics itself, a property that fails once and then doesn't with the same input, and a test that was asked for no inputs at all.

## Steps

Something that changes, such as a container or a protocol, is tested by a run of steps. `Steps` holds the thing and a plain one that's easy to see is right, does the same to both, and compares them. A step is chosen from how the ones before left it.

```calx
import std.check.{Source, Steps, check_steps, same}

struct Queue {
    real: Deque<i32>
    plain: List<i32>
}

enum Op {
    Push(i32)
    Pop
}

impl Steps for Queue {
    type Step = Op

    // With one number in it, whichever that is.
    fn start(s: mut Source) -> Queue {
        let first = i32.wrap(s.int(0, 99))
        var real = Deque<i32>()
        real.push_last(first)
        return Queue { real: real, plain: [first] }
    }

    fn choose(self, s: mut Source) -> Op {
        return if self.plain.is_empty() or s.bool() { Op.Push(i32.wrap(s.int(0, 99))) } else { Op.Pop }
    }

    fn take(mut self, step: Op) {
        match step {
            Push(n) => {
                self.real.push_last(n)
                self.plain.push(n)
            },
            Pop => same(self.real.pop_first() ?? -1, self.plain.remove(0)),
        }
    }

    fn holds(self) {
        same(self.real.len(), self.plain.len())
    }
}

fn main() {
    check_steps<Queue>(steps: 30, runs: 50)
    println("held")    // out: held
}
```

A property that holds for its inputs is a test, not a proof: the one that fails may be another. [`std.model`](model.md) goes through every state of a small system, and [`std.schedule`](schedule.md) through every order of a program's threads.
