---
title: A callback that can't wait
description: "A sound recorder whose callback the compiler checks: what it may not do, how samples reach the disk without a copy, and how a mistake in that is found."
---

# A callback that can't wait

A sound device calls a function of the program's every ten milliseconds or so, with what it has recorded since. The function has to be back before the next call. If it waits for a lock that another thread has, or for memory while the system looks for some, the next samples are lost, and there's a click in the recording that nobody can explain.

This page goes through a small recorder that keeps the last seconds of a sound and saves them when asked. It's in [`examples/sound`](../../examples/sound), a library for a program in any language, with a program in C that uses it. Copy the folder somewhere to follow along: each step changes a file as shown, and shows what `calx` says then.

| File | |
| --- | --- |
| `frames.calx` | A line of arithmetic that the next two share |
| `past.calx` | The samples that are kept |
| `recorder.calx` | What the device's thread does, and what the other one does |
| `sound.calx` | The functions the program calls |
| `checks.calx` | The tests |
| `hosts/host.c` | A program with a made-up device and a made-up disk |

## What the callback does

```text
/// Takes `n` samples, the first of them number `at`. The device calls it, and can't wait, so what the
/// ring has no room for is dropped.
@realtime
pub unsafe fn take(mut self, at: u64, samples: *const f32, n: usize) {
```

It cuts the samples into blocks and puts them in a [ring](../std/ring.md), whose memory was made at the start. That's all it does. Everything that can take its time is on the other thread, which takes the blocks out.

[`@realtime`](../reference/contracts.md) holds the function to that. The compiler goes through all it calls, and all that calls, and refuses the program if any of it can allocate or free memory, take a lock, wait, or go round a loop whose end doesn't show. `sound_data`, which the device's thread calls from outside, has it too, so nothing on the way in is left out.

The samples have numbers, as the device counts them. That's what makes dropping some harmless: the next block says where it belongs, the gap is filled with silence as long as what's missing, and what comes after stays in time with everything else. `sound_missed` says how much there was.

The program has the device and the disk, so it does the calling and the writing:

```console
$ calx build --cdylib sound.calx
$ ./host
save 1: samples 2144 to 6239 in 2 pieces, 0 of them silent
save 2: samples 5504 to 9599 in 2 pieces, 2400 of them silent
2400 samples left out
```

`calx build` wrote `sound.h` beside the library, and `host` is `hosts/host.c` built with it, as [a host in C](native-hosts.md#a-host-in-c) is. Why 2,400 samples were left out comes [below](#samples-the-disk-still-reads).

## When something it calls allocates

`take` is short, and it's easy to see that it's right. What it calls changes later, in another file, by someone who isn't thinking of sound. `until_next` says how many samples come before the next multiple of 64, and the memory they end up in uses it as well. Here it's written another way, which gives the same answer:

```diff frames.calx
-    return n.min(size - usize.wrap(at % u64(size)))
+    let ends = [n, size - usize.wrap(at % u64(size))].to_list()
+    return ends.min() ?? 0
```

Every sample still ends up in the right place, so a test of that finds nothing. But a list is memory:

```console
$ calx build --cdylib sound.calx
frames.calx:5:9: error: dropping `ends`, a `List<usize>`, can give memory back, and `Source.take` is `@realtime`
recorder.calx:32:49: note: `Source.take` calls `until_next` here
frames.calx:5:16: error: this can allocate memory, and `Source.take` is `@realtime`
recorder.calx:32:49: note: `Source.take` calls `until_next` here
frames.calx:5:16: note: instead, make room for it before, or write into a buffer that's passed in
2 errors
```

The message is where the memory is asked for, and says who can't have that and how it gets there. It's the same whether everything was built before or nothing was. Without the contract, this would have been found by a listener, on a busy computer. Put it back:

```diff frames.calx
-    let ends = [n, size - usize.wrap(at % u64(size))].to_list()
-    return ends.min() ?? 0
+    return n.min(size - usize.wrap(at % u64(size)))
```

A C function is a place the compiler can't look into, so a function with a contract can't call one until someone vouches for it, with [`@assume`](../reference/contracts.md#c-functions) and a reason. [`std.probe`](../std/probe.md) looks from the other side: it counts what a thread does as it runs, without asking the compiler, so a test can check that both agree.

## Samples the disk still reads

The other thread puts the blocks in one piece of memory, over and over: sample `n` goes where sample `n - size` was. A save gives the disk the samples where they are, in two pieces if they go over the end of the memory, and copies nothing. So until the disk is done, nothing may take their place. `Past.hold` sees to that, and what comes meanwhile and has no place is left out. That's the 2,400 samples: the made-up disk took as long as five calls of the device.

When is the disk done? Not when the call that starts the write returns, though it reads as if it were:

```diff recorder.calx
-        return some(save)
+        _ = self.past.let_go(save)
+        return some(save)
```

The contract has nothing to say about this. Nothing allocates and nothing waits; it's only wrong. The tests that were written by hand pass, since each ends its save before anything else comes. But [`@property`](../std/check.md) says what's true whatever happens, and makes up what does:

```text
/// Every save has the right sample in each place, or silence for one that was lost, or that came while a
/// save was under way.
@property
fn saves_are_whole(steps: List<Step>) -> bool {
```

A step is that samples come, that some are lost, that someone asks for a save, or that the disk is done with one. The disk is `LateDisk`, one that the test decides about: it reads what it was given only when a step says it's done.

```console
$ calx test checks.calx
ok    a_save_goes_over_the_end
ok    what_is_held_keeps_its_place
ok    what_goes_over_the_end_is_two_pieces
FAIL  saves_are_whole_holds: exit status 101
    saves_are_whole_holds fails after 27 inputs that held:
        steps = [Step.Comes(3), Step.Save, Step.Comes(254), Step.Written]
      to run it again: calx test checks.calx saves_are_whole_holds --replay 1-28xrwfun1g84k-1.0.3.1.2.1.0.72.1.3.0
4 passed, 1 failed
```

It found a run of 23 steps first, and made that smaller until nothing could go. There are 3 samples, a save of them, and 254 more. That's 257, one more than there's room for, so the last takes the place of the first, which the disk hasn't read yet. No smaller number does that. The last line but one runs those four steps alone, in a new process and on any computer:

```console
$ calx test checks.calx saves_are_whole_holds --replay 1-28xrwfun1g84k-1.0.3.1.2.1.0.72.1.3.0
FAIL  saves_are_whole_holds: exit status 101
        steps = [Step.Comes(3), Step.Save, Step.Comes(254), Step.Written]
```

The program in C sees it too. Its disk is as late, and its samples say which one each is:

```console
$ calx build --cdylib sound.calx
$ ./host
save 1: sample 6240 is where 2144 should be
```

The disk says when it's done, with `sound_written`, and nothing else does:

```diff recorder.calx
-        _ = self.past.let_go(save)
-        return some(save)
+        return some(save)
```

```console
$ calx test checks.calx saves_are_whole_holds --replay 1-28xrwfun1g84k-1.0.3.1.2.1.0.72.1.3.0
ok    saves_are_whole_holds
$ calx build --cdylib sound.calx
$ ./host
save 1: samples 2144 to 6239 in 2 pieces, 0 of them silent
```

## Between the two threads

The device's thread and the other one are at it at once, and which goes first is different each time. [`std.schedule`](../std/schedule.md) runs a small case, two blocks and a save, in every order in which it can matter:

```console
$ calx test checks.calx nothing_is_lost
ok    nothing_is_lost_between_the_threads
      verified: it holds in every order, tried in 4 runs of up to 18 steps
```

## After a change

`--affected` runs the tests that a change can matter to, and no others. The first time that's all of them:

```console
$ calx test --affected --explain checks.calx
run   what_is_held_keeps_its_place: it hasn't run before
run   what_goes_over_the_end_is_two_pieces: it hasn't run before
5 passed, 0 failed
```

Now `until_next` is written another way once more, this time without a list:

```diff frames.calx
-    return n.min(size - usize.wrap(at % u64(size)))
+    let left = size - usize.wrap(at % u64(size))
+    return if n < left { n } else { left }
```

```console
$ calx test --affected --explain checks.calx
run   a_save_goes_over_the_end: it always runs, as it can use threads or queues (`Recorder<LateDisk>.turn` > `std.ring.Consumer<Block>.try_pop`)
skip  what_is_held_keeps_its_place: it passed with all it uses as it is now
run   what_goes_over_the_end_is_two_pieces: `until_next` changed
4 passed, 0 failed, 1 unchanged
```

`what_is_held_keeps_its_place` doesn't get to `until_next`, so it's left out. Those that go through the ring run each time: what threads do isn't in the code alone.

## What this doesn't show

- **That the callback is fast enough.** No contract gives a time. The system can stop any thread, for as long as it likes. Measure it, on the computer it's for.
- **What the program around it does.** If the device's thread runs other code too, that's not checked.
- **What a driver or a real disk does.** The made-up ones do what the tests say. They're there to be late and to fail on purpose, which real ones rarely do while someone looks.

[Between two threads](queues.md) has more on what to do when a queue is full, and [A library for C and .NET](native-hosts.md) on the functions a program calls.
