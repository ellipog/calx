---
title: std.model
description: Goes through every state a small system can get into, says which steps lead to one that shouldn't be, and checks the real code beside it.
---

# `std.model`

Looks at every state a small system can get into, as TLA+'s TLC does for its models. When a protocol goes wrong only if two messages cross, or if a worker stops between two steps, a test may never try that order. `verify` tries them all.

A `Machine` is a value that is one state of the whole system. It says what can happen next, and panics in a state that shouldn't be:

```calx
import std.model.{Machine, explore}

// Two workers that each add one to a number, by reading it and then writing one more.
struct Adders {
    number: i32
    locks: bool
    lock: usize?
    // What each has read, and whether it's done.
    read: [i32?; 2]
    done: [bool; 2]
}

impl Machine for Adders {
    // The worker that goes on.
    type Step = usize

    fn steps(self) -> List<usize> {
        var out = List<usize>()
        for i in 0usize..2 {
            if not self.done[i] and (self.lock == none or self.lock == some(i)) {
                out.push(i)
            }
        }
        return out
    }

    fn take(mut self, step: usize) {
        let i = step
        if let n = self.read[i] {
            self.number = n + 1
            self.done[i] = true
            self.lock = none
        } else {
            self.read[i] = some(self.number)
            if self.locks {
                self.lock = some(i)
            }
        }
    }

    fn holds(self) {
        assert(not (self.done[0] and self.done[1]) or self.number == 2, "one of them was lost")
    }

    fn finished(self) -> bool {
        return self.done[0] and self.done[1]
    }
}

fn adders(locks: bool) -> Adders {
    return Adders { number: 0, locks: locks, lock: none, read: [none, none], done: [false, false] }
}

fn main() {
    let good = explore(adders(true))
    println("{good.outcome}, {good.states} states")
    // out: Verified, 9 states
    let bad = explore(adders(false))
    println("{bad.path}")    // out: [0, 1, 0, 0]
}
```

In a test, `verify(adders(true))` does the same, and fails for anything but `Verified` and `Bounded`. It prints the steps to the state that's wrong, of which there are the fewest there can be, and a `--replay` that takes them again. There's no `--replay`, and nothing for `--save` to keep, when something owed never comes or when `verify_against` finds the real code doing something else: running the test again finds the same.

An overflow or an index past the end is found because it panics, in `take` or in `holds`, as it would in the program. A model says nothing about who owns what or which views overlap, which is the [ownership](../reference/ownership.md) checker's part.

| A `Machine` has | |
| --- | --- |
| `steps(self)` | What can happen in this state |
| `take(mut self, step)` | Makes one of those happen |
| `holds(self)` | Panics if the state shouldn't be. Called for every state |
| `finished(self)` | Whether the system may stop here. A state with no steps is a deadlock unless it may |
| `owes(self)` | Whether something is still to come, such as an answer to a request. From every such state it must be possible to get to one where nothing is |
| `canonical(self)` | The one state that stands for all those that are the same but for names, so that three workers that differ only in number are one case, not six |

Only `steps` and `take` have to be written.

## What the answer means

| `Outcome` | |
| --- | --- |
| `Verified` | Every state the machine can get into was looked at, and none breaks a rule |
| `Bounded(n)` | So was every state within `n` steps, which is what `Limits { depth: some(n) }` asked for, and there are others |
| `Failed { why, at }` | A state breaks a rule, or is a deadlock |
| `Owed(why)` | Something owed may never come |
| `Inconclusive(why)` | It ran out of states, steps, memory or time, so it can't say. `verify` fails |

`Verified` is a proof about the machine: as it's written, from the state it was given. It says nothing about more workers than the machine has, or about a program that the machine was meant to describe and doesn't. States that have the same hash are compared in full, so two are never taken for one. A `canonical` is tried on the first state that each one it gives stands for, but that it's right for the others isn't proved.

`Limits` holds how far to look: `depth`, `states`, `steps`, `memory`, `milliseconds`, and `within`, which asks that what's owed comes in that many steps, whichever they are.

Time and memory are looked at between states, so one slow step isn't cut short.

`explore(start, limits)` gives a `Report` in place of failing a test, and `reaches(start, goal)` says whether some state can be reached, which is worth asking of a machine that passes: one with no way to get to the interesting state passes too. It doesn't use `canonical`, since a goal can tell apart the states that makes one, so it can have more states to look at than `verify`. It panics where it can't say.

## Beside the real code

A machine and the code it describes come apart as the code changes. `verify_against<S, R>(start)` checks the machine, then takes every step out of every state in the real code as well, and tests that the two agree after each. `R` says how, with `Beside<S>`:

| `Beside<S>` has | |
| --- | --- |
| `start(s)` | The real thing as it is in the state `s` |
| `take(mut self, step)` | Does what the step says |
| `agrees(self, s)` | Panics if it isn't as the machine says |

This looks at every state as it is, without `canonical`, and `Limits` holds for it by itself. The machine says which steps there are, so what the real code can do and the machine can't isn't found. `tests/mail/region_ticks.calx` has a larger example: regions of a world that tick in a `parallel for` and hand entities to each other through [`std.mail`](mail.md), with each mistake it guards against made on purpose.

For real threads, [`std.schedule`](schedule.md) runs the program itself in every order.
