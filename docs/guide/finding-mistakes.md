---
title: Finding mistakes
description: "One small program checked with made-up inputs, in every order things can happen in, on a network in memory, and after each change only where it matters."
---

# Finding mistakes

A test written by hand tries what its author thought of. This page puts two mistakes that such a test misses in a program, one after the other, and finds both. The program is [`examples/checking/once.calx`](../../examples/checking/once.calx). Copy it somewhere to follow along: each step changes it as shown, and shows what `calx` says then.

It adds amounts on another computer, each exactly once, over a network that can lose a packet, bring it twice, or bring it late. One side asks for an addition, and asks again until the answer comes. The other makes it, and answers. The whole file has six tests, and they pass:

```console
$ calx test once.calx
ok    a_repeated_packet_is_added_once
ok    each_is_made_once
      verified: all 99 states, 653 steps between them, 8 deep
ok    the_total_is_right_in_any_weather
ok    a_packet_reads_back_holds
```

The first is one anyone would write: a packet that comes twice is added once.

## With made-up inputs

A packet is written as bytes and read back. This change makes `read` take only half of the amount:

```diff
-import std.bytes.{i64_le, put_i64_le, put_u32_le, u32_le}
+import std.bytes.{put_i64_le, put_u32_le, u32_le}
```

```diff
-        return some(Packet.Add(u32_le(b, 1), i64_le(b, 5)))
+        return some(Packet.Add(u32_le(b, 1), i64(u32_le(b, 5))))
```

The other tests go on passing: none of them reads back a packet with an amount too large for half the bytes, or below 0. [`@property`](../std/check.md) says what's true of every packet, and tries it with a hundred it makes up:

```text
@property
fn a_packet_reads_back(p: Packet) -> bool {
    return read(write(p)) == some(p)
}
```

```console
$ calx test --save once.calx reads_back
FAIL  a_packet_reads_back_holds: exit status 101
    a_packet_reads_back_holds fails after 3 inputs that held:
        p = Packet.Add(0, -1)
      `a_packet_reads_back` is false, at once.calx:134
      it was first p = Packet.Add(1, -4611686018427387904)
      to run it again: calx test once.calx a_packet_reads_back_holds --replay 1-1abicwk8sub95-0.0.2
      saved in once.cases
```

What it found first was a large number. It then looked for a smaller packet that fails the same way, and -1 says plainly what's wrong. The inputs come from a seed that's made from the test's name, so they're the same on every computer until the test changes, and the last command but one tries that packet alone:

```console
$ calx test once.calx a_packet_reads_back_holds --replay 1-1abicwk8sub95-0.0.2
FAIL  a_packet_reads_back_holds: exit status 101
        p = Packet.Add(0, -1)
```

`--save` put the packet in `once.cases`. Kept with the code, it's tried first from then on, whatever the seed. Put `read` right again:

```diff
-import std.bytes.{put_i64_le, put_u32_le, u32_le}
+import std.bytes.{i64_le, put_i64_le, put_u32_le, u32_le}
```

```diff
-        return some(Packet.Add(u32_le(b, 1), i64(u32_le(b, 5))))
+        return some(Packet.Add(u32_le(b, 1), i64_le(b, 5)))
```

```console
$ calx test once.calx a_packet_reads_back_holds --replay 1-1abicwk8sub95-0.0.2
ok    a_packet_reads_back_holds
```

## In every order

To add each amount once, it seems enough to remember the last addition, and pass over it if it comes again:

```diff
-    /// How many are made.
-    made: u32 = 0
+    /// The last one made.
+    last: u32? = none
```

```diff
-            if number > self.made {
-                return none
-            }
-            if number == self.made {
-                self.total += amount
-                self.made += 1
-            }
+            if self.last != some(number) {
+                self.total += amount
+                self.last = some(number)
+            }
```

```console
$ calx test once.calx repeated_packet
ok    a_repeated_packet_is_added_once
```

A test of what comes in which order only tries the orders its author thought of. [`std.model`](../std/model.md) tries them all. `Exchange` in the example holds the real `Asker` and `Adder`, and the packets on their way between them. It says what can happen next, which is that a packet is sent, comes, comes and is brought again, or is lost, and what must be true whatever happens:

```console
$ calx test once.calx made_once
FAIL  each_is_made_once: exit status 101
    each_is_made_once breaks a rule after 6 steps, the fewest that do:
        start: Exchange { asker: Asker { amounts: [1, 10], known: 0 }, adder: Adder { total: 0, last: none }, there: [], back: [] }
        1. Ask: Exchange { asker: Asker { amounts: [1, 10], known: 0 }, adder: Adder { total: 0, last: none }, there: [Add(0, 1)], back: [] }
        2. Comes(0, true): Exchange { asker: Asker { amounts: [1, 10], known: 0 }, adder: Adder { total: 1, last: some(0) }, there: [Add(0, 1)], back: [Made(0)] }
        3. Answered(0, false): Exchange { asker: Asker { amounts: [1, 10], known: 1 }, adder: Adder { total: 1, last: some(0) }, there: [Add(0, 1)], back: [] }
        4. Ask: Exchange { asker: Asker { amounts: [1, 10], known: 1 }, adder: Adder { total: 1, last: some(0) }, there: [Add(0, 1), Add(1, 10)], back: [] }
        5. Comes(1, false): Exchange { asker: Asker { amounts: [1, 10], known: 1 }, adder: Adder { total: 11, last: some(1) }, there: [Add(0, 1)], back: [Made(1)] }
        6. Comes(0, false)
      assertion failed: the total is 12, at once.calx:203:9
```

The first addition is brought a second time, late, after the second one was made. By then it isn't the last, so it's added again. No shorter run goes wrong, so all six steps matter.

## On a network in memory

The model leaves out time: how long to wait before asking again, and how that goes with packets that take longer. `exchange` in the example runs both sides over [`SimNet`](../std/sim.md), which loses, repeats and delays packets as a seed decides, with a clock that goes on to the next thing that happens. A test runs it with five hundred seeds, twelve minutes of its own time in all, and is done at once. It finds the mistake too:

```console
$ calx test once.calx any_weather
FAIL  the_total_is_right_in_any_weather: exit status 101
    panic at once.calx:257:9: assertion failed: with seed 1 the total is 11122
```

Seed 1 does the same every time, on every computer, so it can be looked at for as long as it takes. A model tries every order of a small system, and says so. A simulation tries the real one at its real size, but only the orders it comes across. Remember how many are made, not which was last, and both hold:

```diff
-    /// The last one made.
-    last: u32? = none
+    /// How many are made.
+    made: u32 = 0
```

```diff
-            if self.last != some(number) {
-                self.total += amount
-                self.last = some(number)
-            }
+            if number > self.made {
+                return none
+            }
+            if number == self.made {
+                self.total += amount
+                self.made += 1
+            }
```

```console
$ calx test once.calx
ok    a_repeated_packet_is_added_once
ok    each_is_made_once
      verified: all 99 states, 653 steps between them, 8 deep
ok    the_total_is_right_in_any_weather
ok    a_packet_reads_back_holds
```

`verified` tells the proof from the tests. It's true of two additions with at most two packets on their way each way: in no order of those can the total be wrong. `owes` in the example adds that both can still be made, whatever happened so far. That they are in the end isn't shown, since a network can lose every packet. It takes for granted that `Exchange`, which passes packets on as they are and not as bytes, does what the program does, and that a step depends on nothing but the state it's taken in.

## After each change

`--affected` runs only the tests that a change can matter to, and `--explain` says why. The first time that's all of them, as runs without the option don't count:

```console
$ calx test --affected --explain once.calx
run   a_repeated_packet_is_added_once: it hasn't run before
run   one_ahead_of_its_turn_isnt_made: it hasn't run before
run   other_bytes_are_no_packet: it hasn't run before
run   each_is_made_once: it hasn't run before
run   the_total_is_right_in_any_weather: it hasn't run before
run   a_packet_reads_back_holds: it hasn't run before
```

Ask again after half the time:

```diff
-            next = net.now + 100 * MS
+            next = net.now + 50 * MS
```

```console
$ calx test --affected --explain once.calx
skip  a_repeated_packet_is_added_once: it passed with all it uses as it is now
skip  one_ahead_of_its_turn_isnt_made: it passed with all it uses as it is now
skip  other_bytes_are_no_packet: it passed with all it uses as it is now
skip  each_is_made_once: it passed with all it uses as it is now
run   the_total_is_right_in_any_weather: `exchange` changed
skip  a_packet_reads_back_holds: it passed with all it uses as it is now
ok    the_total_is_right_in_any_weather
1 passed, 0 failed, 5 unchanged
```

Only one test can reach `exchange`. A test that reads the clock, a file or anything else outside the program runs each time, since the code doesn't say what it will find there. `unsafe` code can hide such a thing: a test whose result hangs on memory that was never written [can be left out](../reference/command.md#only-what-a-change-can-matter-to). `calx test` without the option runs everything, as it always does, and that's what to do before a release. `--all` does that too, and fails if a test that `--affected` would have left out does.

## Which to use

| To find | Use |
| --- | --- |
| A value nobody thought of | [`std.check`](../std/check.md) |
| An order nobody thought of, in a protocol that can be written down small | [`std.model`](../std/model.md) |
| An order in which threads or queues go wrong | [`std.schedule`](../std/schedule.md) |
| What happens when the network, the disk or the clock misbehaves | [`std.sim`](../std/sim.md) |
| What happened in a run that went wrong somewhere else | [`std.replay`](../std/replay.md), and [`calx replay`](../reference/command.md#playing-a-log) |

Each closes a gap that another leaves, and leaves one of its own:

| | What it adds | What it doesn't show |
| --- | --- | --- |
| The compiler | No value is used after it's gone, unset or changed from two threads, in every run there can be | That the answer is right. Code in `unsafe` is taken at its word |
| A test | The answer is right for the values in it | Any other value |
| `std.check` | Values nobody wrote down, and the smallest that fails | The values it didn't try: it's a test, never a proof |
| `std.model` | Every state and every order of a small system | That the program does what the model does, unless `verify_against` holds the two together, and then only for the steps the model has and one way to each state |
| `std.schedule` | Every order that can matter of what the real code's threads do through the runtime: queues, locks, atomics, `Global`s | Memory shared with `unsafe` and no `point()`, weaker orders of atomics, files that threads share, and iterations of a `parallel for` at the same moment |
| `std.sim` | What goes wrong outside the program, decided by a test | What a particular disk, network or system does |
| `std.replay` | The run that did go wrong, if it was recorded | Any other run, what the program didn't give to the tape, and the order threads went in |

Everything here is run by Calx itself: there's no solver or other program to install.
