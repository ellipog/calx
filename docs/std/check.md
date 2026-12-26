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
      `few_sides` is false, at shapes.calx:11
      it was first s = Shape.Named { name: "\\H", sides: [1, -43, -24] }, _other = some(true)
      made smaller 6 times in 273 tries, seed 15861544478834884768
      to run it again: calx test shapes.calx few_sides_holds --replay 1-33xmq50j8ky3r-2.0.1.0.1.0.1.0.0.0
```

A property that gives `false` is named with the line it starts at, or that of its first statement in a release build. One that panics is named with where it did, and `same(got, expected)` says what it got and what it should have.

The inputs follow from a seed made from the test's name, so a test that passes keeps passing until the code changes. [`calx test`](../reference/command.md#testing) takes `--seed N` for others, `--seed random` for others each time, `--inputs N` for more, `--replay` for one, and `--save` to keep what fails in `shapes.cases`, whose inputs are tried first from then on.

What `--replay` takes has three parts: the version of how an input is written down, `1`; a hash of what could be chosen at each step, which is the version of the function that made it; and the choices.

## Making inputs

A `@property` can take numbers, `bool`, `char`, `rune` and `String`, optionals, tuples, arrays, lists, boxes, sets and maps of them, in one another as deep as you like. `@arbitrary` does the same for a struct or an enum whose every value is right, which can then be in them too. For one that has rules of its own, write a function that takes a `Source`:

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
| `check(make, holds, inputs: 100, milliseconds: 300000)` | Tests that `holds` doesn't panic for what `make` makes |
| `check_any(\|x: T\| ..., inputs: 100)` | The same for a type that has `Arbitrary`: a number, `bool`, `char`, `rune`, `String`, a list of those, or a type with `@arbitrary` or an `impl` of its own. An optional, a tuple, a set or a map has none, so make one with a function, or take it in a `@property` |
| `check_written(make, holds, written, inputs: 100)` | The same for one that has no `Display`, with a function that writes it |
| `check_smaller(make, smaller, holds, inputs: 100)` | The same with [a shrinker of one's own](#making-one-smaller) |
| `find(make, holds, inputs: 1000, seed: 1) -> T?` | The smallest input found that `holds` panics for. It prints nothing and fails nothing |
| `same(got, expected)` | Panics unless the two are equal, and says what both are |
| `assume(fits)` | Passes over an input unless `fits`. A test most of whose inputs are passed over fails, since it tests little |
| `any<T>` | The function that makes any value of `T`, as in `s.list(0, 10, any<i32>)` |

The function a test makes its inputs with is handed its `Source`. Elsewhere, as in a test of such a function, there are two ways to make one:

| Constructor | Makes |
| --- | --- |
| `Source.new(seed)` | A `Source` whose values follow from `seed`: the same seed gives the same ones |
| `Source.from_choices(choices)` | One that gives back the values made from `choices`, the numbers another `Source` wrote down, which its `choices()` gives. Once they run out, it gives the plainest of each kind |

A `Source` answers with a value each time it's asked. Both ends of a range are included.

| Method | Gives |
| --- | --- |
| `int(lo, hi)`, `uint(lo, hi)`, `index(lo, hi)` | An `i64`, a `u64` or a `usize`. The ends of a range, zero, and values next to powers of two come up far more often than chance would have it |
| `bool()`, `pick(n)`, `one_of(items)` | One of a few, `pick` as a number under `n` |
| `float()`, `float32()` | Any `f64` or `f32`: both zeros, the infinities, NaNs with other bits, the least and the greatest there are, and any other pattern of bits |
| `float_in(lo, hi)` | An `f64` between the two |
| `rune()`, `text(lo, hi)` | A rune, or a text of so many: letters mostly, then quotes, line ends, accents that join the letter before, letters that go from right to left, and runes of 2, 3 and 4 bytes up to the last |
| `bytes(lo, hi)` | Any bytes |
| `broken_text(lo, hi)` | The bytes of a text of up to so many runes, with a few mistakes in it: cut short, a bit flipped, a byte put in or left out, a rune written with more bytes than it needs, half of a surrogate pair, or a number over the last rune |
| `list(lo, hi, item)`, `maybe(item)` | A list of so many, or an optional, made by `item` |
| `luck(most)` | What decides what goes wrong in [`std.sim`](sim.md)'s network and files, or anything else that takes a `Chances`: a `Luck` of up to `most` numbers, after which nothing goes wrong |
| `variant(n, ends)` | A number under `n`, for which variant of a type to make, of which the first `ends` hold no other value of the type |
| `nested(item)` | What `item` makes, for a function that calls itself |
| `refuse()` | Nothing. The input is passed over, as with `assume` |

### How much

- A type that holds itself, in a list, a box or an optional or by way of another type, has values that end: `@arbitrary` makes the variants that hold others less and less often, and from 24 values deep, or 8 in an input that's big already, none where it can. A function of one's own that calls itself does the same if it goes through `nested` or `variant`. A type with no value that ends is a panic, once one is 1,000 deep.
- An input is made from 65,536 choices at most. After them each choice is the plainest one, so a list ends, and after 1,048,576 it's a panic, for a function that never ends.
- A test that passes over 5 times as many inputs as it should try, and 100 more, fails.
- Three more things fail a test, which says which it was: a function that panics while it makes an input, a property that fails once and then doesn't with the same input, and a test that was asked for no inputs or no steps at all.
- A test gets 5 minutes, `milliseconds` changes that, and one that needs more fails and says how many inputs held. It's looked at between inputs. `calx test --timeout` ends one that never comes back.
- A failing input is tried 4,000 times or for 20 seconds, whichever comes first, to make it smaller.

## Making one smaller

A `Source` writes each answer down as a number, and a smaller input is one made from fewer or smaller numbers. So whatever a function makes can be made smaller without the function doing anything for it, and it always follows the function's own rules: the `Range` above never ends before it starts. While it's made smaller, the panic has to stay at the same place, and an error has to say the same but for its numbers and what it quotes, so one mistake doesn't turn into another.

So few types need a shrinker. One helps where no choice leads to the simpler value, as when a function picks a whole file from a few. `check_smaller` takes a function that gives the values that are simpler than one, the simplest first, each of them as right as that one. It's called once other choices don't help, and goes on for as long as one of its values fails too, up to 1,000 times.

```calx
import std.check.{Source, check_smaller}

const FILES: [str; 2] = ["[a]\nx=1\n[b]", "[a]\ny=2\n[b]\nx=3\nx=4\n[c]"]

struct File {
    lines: List<String>
}

impl Display for File {
    fn show(self) {
        print("{self.lines}")
    }
}

fn file(s: mut Source) -> File {
    return File { lines: FILES[s.index(0, 1)].lines() }
}

// The same without one of its lines, other than the first.
fn without_one(f: File) -> List<File> {
    var out = List<File>()
    for i in 1..f.lines.len() {
        var lines = f.lines.copy()
        _ = lines.remove(i)
        out.push(File { lines: lines })
    }
    return out
}

fn main() {
    check_smaller(file, without_one, |f| assert(f.lines[0] == "[a]"))
    println("held")    // out: held
}
```

## Inputs that are kept

`calx test --save` adds a failing input to a file beside the test's, `shapes.cases` for `shapes.calx`, and each input there is tried before any other from then on. It's a line with the test's name, what `--replay` takes, a hash of the input as it was printed and what each choice gave, and after `  # ` the input itself, up to 1,000 bytes of it. A line is 16,384 bytes at most, and there are 100 for a test at most; one that takes more isn't kept, and the test says so.

The function that makes the input may change, so that the same choices make something else. The input is then looked for again, by giving the same answers in another order, with others between. It has to come out exactly as it was printed. Then it's tried, and the test says that it's made in another way now, whether it holds or not. When none is found, because the type has another field, say, the test says so and fails even if every other input holds, since what went wrong once isn't tested any more. Take the line out when that's meant. Looking takes 10 seconds at most for all of a test's lines. `--replay` does the same for an input that's in the file, and one that isn't, whose choices are all there is of it, is tried only if they're still between the same things.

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
