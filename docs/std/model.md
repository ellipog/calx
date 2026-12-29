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

In a test, `verify(adders(true))` does the same, and fails for anything but `Verified` and `Bounded`. It prints the steps to the state that's wrong, of which there are the fewest there can be, and a `--replay` that takes them again.

| A `Machine` has | |
| --- | --- |
| `steps(self)` | What can happen in this state |
| `take(mut self, step)` | Makes one of those happen |
| `holds(self)` | Panics if the state shouldn't be. Called for every state, the first ones too |
| `requires(self, step)` | Panics if the step needs something that isn't so. Called before each |
| `ensures(self, was, step)` | Panics if the step hasn't done to `was` what it should have. Called after each |
| `finished(self)` | Whether the system may stop here. A state with no steps is a deadlock unless it may |
| `owes(self)` | Whether something is still to come, such as an answer to a request |
| `fair(self, step)` | Whether to take for granted that the step happens in the end, if the system is in this state again and again |
| `canonical(self)` | The one state that stands for all those that are the same but for names, so that three workers that differ only in number are one case, not six |

Only `steps` and `take` have to be written.

For a system that can start in more than one way, `verify_from(starts)` takes a `List` of states and looks at what comes after each. The steps it prints begin with the one they start from.

## What the answer means

| `Outcome` | |
| --- | --- |
| `Verified` | Every state the machine can get into was looked at, and none breaks a rule |
| `Bounded(n)` | So was every state within `n` steps, which is what `Limits { depth: some(n) }` asked for, with what can happen in the last of them, and there are others. If the depth takes in every state, it's `Verified` |
| `Failed { why, at }` | A state breaks a rule, or is a deadlock |
| `Owed(why)` | Something owed may never come, or not in time |
| `Inconclusive(why)` | It ran out of states, steps, memory or time, so it can't say. `verify` fails |
| `Unsupported(why)` | The value isn't all there is to a state, so looking at each once shows nothing. `verify` fails |

`Verified` is a proof about the machine: as it's written, from the states it was given. It says nothing about more workers than the machine has, or about a program that the machine was meant to describe and doesn't.

Two states are the same if they're `==`. Those that only have the same hash are compared in full, so they're never taken for one. But a `==` written by hand that leaves out a field which matters later, or a step that reads or changes something outside the value, such as a `Global` or a file, would make one state of two that go on in different ways. So some steps are taken a second time, some ways through the machine are followed without putting any states together, and a difference is `Unsupported`, and so is a state on one of them that wasn't looked at. With `keep`, that last is only known while no state has been let go. That finds most such mistakes, and proves nothing: with the `==` and hash the compiler makes, and steps that only use the value, there's nothing to find.

A `canonical` is tried on the first state that each one it gives stands for: the same steps have to lead to the same states but for names, and what it says of itself has to be the same. That it's right for the others isn't proved.

At the depth limit the search looks one step further to see whether every step leads back to a known state. It tries a first substitution there too. If the two states differ in what can happen, the answer is `Bounded`. Raise the depth by one to see the failure.

## What's owed

A state that `owes` something says that an answer, a delivery or a turn is still to come. There are three things to ask of it, and none of them is asked of a machine that owes nothing:

| `Limits` | Asks that |
| --- | --- |
| Nothing said | It stays possible: from every state that owes something there's a way to one that doesn't. Whether that way is ever taken isn't asked |
| `comes: true` | It happens in the end, whichever steps are taken. Steps that go round without it are `Owed` |
| `within: some(n)` | It happens in at most `n` steps, whichever they are. It takes the place of `comes`, which asks for less. `fair` changes nothing here |

Many protocols only come to an end if luck does. A message that can be lost each time it's sent may be lost for ever, and `comes` finds that. If that's not to count, `fair` says which steps can't be put off for ever, and the answer names them:

```calx
import std.model.{Limits, Machine, explore}

// A message that's sent until it comes.
struct Line {
    sent: bool
    there: bool
    lucky: bool
}

enum Move {
    Send,
    Lose,
    Come,
}

impl Machine for Line {
    type Step = Move

    fn steps(self) -> List<Move> {
        return if self.there { [] } else if self.sent { [Move.Lose, Move.Come] } else { [Move.Send] }
    }

    fn take(mut self, step: Move) {
        self.sent = step == Move.Send
        self.there = step == Move.Come
    }

    fn finished(self) -> bool {
        return self.there
    }

    fn owes(self) -> bool {
        return not self.there
    }

    // Sent again and again, it comes in the end.
    fn fair(self, step: Move) -> bool {
        return self.lucky and step == Move.Come
    }
}

fn main() {
    let any = Line { sent: false, there: false, lucky: false }
    println("{explore(any).outcome}")    // out: Verified
    println("{explore(any, Limits { comes: true }).outcome}")
    // out: Owed(what's owed may never come: the last steps can go round for ever)
    let lucky = explore(Line { sent: false, there: false, lucky: true }, Limits { comes: true })
    println("{lucky.outcome}, if {lucky.fair} happens in the end")
    // out: Verified, if [Come] happens in the end
}
```

So a proof that something comes is only as good as what `fair` takes for granted, and that something happens at all for as long as something can. Where a machine has a step that waits, such as time that passes, it has to say so.

With a `depth`, something owed near the end of it may come later. Then the answer is `Bounded` and says that this isn't known, which `Report.unsettled` holds too. If the steps up to there already show that it can't come, or that it takes longer than `within`, that's `Owed` as always.

## How far to look

| `Limits` | |
| --- | --- |
| `depth` | How many steps from the start. A check that gets there says what it covered, and passes |
| `states`, `steps` | How many states to look at, and how many steps to take |
| `milliseconds` | How long it may take. The clock is looked at before each step, so only a step that takes long can go past it |
| `memory` | How many bytes the process may use, looked at about once a millisecond, and once the table of states has grown, which can go past it by about as much again |
| `keep` | Goes depth first and keeps only this many states |

One that comes to any of the others than `depth` is `Inconclusive`, and so fails.

A check goes breadth first and keeps every state it has seen. With too many of them for memory, `keep: some(n)` keeps `n`, and those on the way to the one it's at, and looks again at what it has let go. That takes longer, and may take very much longer in a machine whose states can be reached in many ways, so give it a `depth` too. Within the same depth it finds what the other search finds, by as few steps, but it can't tell whether what's owed comes in the end: only `within` goes with it.

`explore(start, limits)` and `explore_from(starts, limits)` give a `Report` in place of failing a test, and `reaches(start, goal)` says whether some state can be reached, which is worth asking of a machine that passes: one with no way to get to the interesting state passes too. `reaches` looks at each state as it is, without `canonical`, since a goal can tell apart the states that makes one, so it can have more of them to look at than `verify`. It panics where it can't say.

## Beside the real code

A machine and the code it describes come apart as the code changes. `verify_against<S, R>(start)` checks the machine, then takes every step out of every state in the real code as well, and tests that the two agree after each. `R` says how, with `Beside<S>`:

| `Beside<S>` has | |
| --- | --- |
| `start(s)` | The real thing as it is in the state `s` |
| `take(mut self, step)` | Does what the step says |
| `agrees(self, s)` | Panics if it isn't as the machine says |

It's one check with one answer, so the limits are for both parts, but for `steps`, of which each has as many. The real code is taken from the start for every step, and all of those count, so a long chain of states runs out of them sooner than the machine does. With a `depth`, the real code is taken that far too, and if all the states are within it, through the steps out of the last of them as well. A failure says which steps the two come apart after, and `--replay` takes them again in both. Each state is come to by the fewest steps there from the start, not by every way there is, so real code that remembers how it got there may differ on another. And the machine says which steps there are, so what the real code can do and the machine can't isn't found. It looks at every state as it is, without `canonical`. `tests/mail/region_ticks.calx` has a larger example: regions of a world that tick in a `parallel for` and hand entities to each other through [`std.mail`](mail.md), with each mistake it guards against made on purpose.

For real threads, [`std.schedule`](schedule.md) runs the program itself in every order.
