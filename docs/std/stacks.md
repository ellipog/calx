---
title: std.stacks
description: The stacks of a program's threads, read while it runs, for a program that has to say what it's stuck on, as Java's jstack and Python's faulthandler.dump_traceback give them, and an end to the program that works whatever its threads are doing.
---

# `std.stacks`

A panic's trace says which calls the thread that panicked was in. A program that has stopped answering doesn't panic: a thread of it waits for something that never comes, or goes round a loop for ever. Another of its threads can look at that one, and say which calls it's in, as Java's `jstack` and `ThreadMXBean.dumpAllThreads` and Python's `faulthandler.dump_traceback(all_threads=True)` do (CLX-850).

```calx
import std.panic.{pop_context, push_context_values}
import std.stacks
import std.thread
import std.thread.{Task}

struct Saver {
    r: Receiver<i32>
}

fn next_chunk(r: Receiver<i32>) -> i32 {
    var mine = r.share()
    return mine.wait() ?? 0
}

impl Task for Saver {
    fn run(own self) {
        thread.set_name("saver")
        push_context_values("region", [0, -1])
        _ = next_chunk(self.r)
        pop_context()
    }
}

fn main() {
    let chunks = Receiver<i32>()
    var to_saver = chunks.sender()
    unsafe {
        let t = Thread.spawn(Saver { r: chunks })
        thread.sleep(200000000)
        // Every other thread, within half a second.
        for s in stacks.look(500000000) {
            println("{s.name}, {s.context[0]}, read: {s.read}")    // out: saver, region 0 -1, read: true
            println("{s.trace().contains("next_chunk(")}")         // out: true
        }
        to_saver.send(1)
        t.join()
    }
}
```

The whole trace of that thread has the runtime's functions and the C library's too, since what a thread is stuck in is often one of those:

```
	at pthread_cond_timedwait(libc.so.6+0x97701)
	at q_wait_ms(calx_thread.c:114)
	at cx_queue_wait(calx_thread.c:359)
	at saver.next_chunk(saver.calx:12)
	at saver.Saver.Task.run(saver.calx:19)
	...
```

## Items

| Item | Gives |
| --- | --- |
| `unsafe { look(within_ns) } -> List<Stack>` | Every thread of the program but this one, looked at within `within_ns` nanoseconds |
| `unsafe { look_at(id, within_ns) } -> Stack?` | The thread whose `thread_id()` is `id`. `none` if it has ended, if it's this one, or if another look kept this one waiting all that time |
| `thread_id() -> u64` | This thread's number, the system's own, which `top -H` and debuggers show |
| `traces(stacks: List<Stack>) -> List<String>` | Each stack's `trace`, the program's line tables read once for them all |
| `unsafe { prepare() }` | Does early what the first look would do ([below](#a-watchdog)) |
| `unsafe { exit_in(ms, status) }` | Ends the program with `status` once `ms` milliseconds have gone by, whatever its threads are doing ([below](#ending-a-stuck-program)) |

A `Stack` is what a look found of a thread:

| | |
| --- | --- |
| `id: u64`, `name: String` | Its number, and its name: `main`, `thread 2`, `worker 3`, or what [`set_name`](thread.md) gave it |
| `read: bool` | Whether its calls could be read |
| `state: String` | What the system says a thread whose calls weren't read is doing, such as `state D in nfs_wait_bit_killable, system call 0` on Linux. Empty for one that was read |
| `cpu_ns: u64` | The processor time it had used since it started. Of two looks, it tells a thread that's working from one that waits. It steps by 15.6 ms on Windows |
| `context: List<Context>` | The [context](panic.md#context) it had pushed, innermost first, and that of the owner of a `parallel for` it runs a part of |
| `cut: bool` | Whether it had more calls than the innermost 128, which are all a look keeps |
| `s.trace() -> String` | Its calls, innermost first, a line each, as a panic's trace has them, with C's functions too. One with no line known has its place in its file, and one with no name only that |
| `s.places() -> String` | The same calls only as places, `\tat game+0x12f0`, read from no file. With the same build of the program, `llvm-symbolizer` or `addr2line` names them later |

`look` finds `main`, the threads `Thread.spawn` and std's modules started, and `parallel for`'s workers, not those C code started. Looking and starting threads depend on timing, so they're `unsafe`, as [`Thread.spawn`](thread.md) is.

`std.stacks` works in programs and in libraries, a [static library](../reference/embedding.md) too, where it finds the threads the library started. WebAssembly has no threads, so importing it there is an error.

## What a look does to the threads

They go on from where they were: a sleep lasts as long as it was asked to, and a wait goes on waiting. A look at a healthy program takes well under a millisecond, and each thread is held up for the microseconds that reading its calls takes, tens of them for a deep stack. Threads start and end as usual while a look waits for one that doesn't answer.

- **On Linux and macOS**, each thread is sent SIGURG, all of them at once, and reads its own stack in the handler. One that hasn't answered 10 ms later is sent it again. Every system ignores that signal unless a program handles it, and the handler is there only while a look runs. A handler the program or a library had is put back after, and gets the signals that aren't a look's. A system call that waits is started again (`SA_RESTART`), apart from the few the system never starts again, such as `poll` and `nanosleep`: std starts those again itself, and C code that a library brings must take `EINTR`, as any code that shares a process with signals does.
- **On Windows**, each thread is stopped while its registers and its stack are copied, then walked from the copy as it runs on.
- **A thread that doesn't answer in time** has `read` false. On Linux and macOS that's one that waits in the system for something no signal can interrupt, such as a disk or a network drive that's gone: `state` says what the system knows. One whose signals are blocked doesn't answer either. A thread that ends before it has answered is left out.
- **The time is one limit for all of them**, not one for each, so a program with a hundred stuck threads takes no longer to look at. Looks are made one at a time, so a second thread's look waits for the first's, within its own limit.
- **A damaged stack** can lead a look to memory that isn't there, or on 64-bit Arm Linux to a return address whose signature is wrong, which is an illegal instruction. Then it keeps what it had found, and the program goes on. A library built with `--staticlib` or `--cdylib` handles such a fault itself while a look runs, SIGSEGV and SIGBUS on Linux, SIGILL too on 64-bit Arm Linux, and an exception on Windows, and leaves any other to its host.

Naming the calls is slower than reading them: it reads the line tables of the program's file, or its PDB on Windows, which takes from a few milliseconds to a second or so for a large program. A report that may be cut off writes `places()` first, and [`std.build`](build.md)'s ID beside them, then `trace()`.

## A watchdog

A thread that watches another can't rely on much once that one is stuck, since it may be stuck with a lock everyone needs, the allocator's or the loader's. So it gets ready while the program is well:

```calx
import std.process.{exit}
import std.stacks
import std.thread
import std.thread.{Task}

// Hears from the main thread each turn, and says where it is if it hasn't for a while.
struct Watchdog {
    main: u64
    turns: Receiver<u64>
}

impl Task for Watchdog {
    fn run(own self) {
        var turns = self.turns.share()
        var last: u64 = 0
        while let turn = unsafe { turns.wait_for(500000000) } {
            last = turn
        }
        unsafe {
            // Whatever happens to the report, the program ends within ten seconds.
            stacks.exit_in(10000, 1)
            println("stuck in turn {last}")    // out: stuck in turn 3
            if let s = stacks.look_at(self.main, 1000000000) {
                println("{s.trace().contains("do_turn(")}")    // out: true
            }
        }
        exit(1)    // status: 1
    }
}

fn do_turn(n: u64) {
    if n == 3 {
        // Something that never comes.
        unsafe { thread.sleep(600000000000) }
    }
}

fn main() {
    let turns = Receiver<u64>()
    var to_watchdog = turns.sender()
    unsafe {
        stacks.prepare()
        _ = Thread.spawn(Watchdog { main: stacks.thread_id(), turns: turns })
    }
    for n in 1u64..=10 {
        to_watchdog.send(n)
        do_turn(n)
    }
}
```

`prepare` allocates what looks need, loads the unwinder's library on Linux, and starts the two threads that `exit_in` uses. It returns once both run, as a thread on Windows can't start while another holds the heap's lock.

## Ending a stuck program

What stopped the program can stop the report about it too. `exit_in` sets a time by which the program has ended whatever happens: a watchdog calls it before it makes its report. The program ends as soon as the report is done and it calls `exit` or returns, and otherwise once the time is up, with `status`, after writing to standard error:

```
calx: the program didn't end within 10000 ms
thread main:
while: tick 1200
	at libc.so.6+0x97701
	at game+0x1c5a4
	...
```

That's each thread's calls as the last look found them, only as places, since naming them may be what took so long. What standard output had waiting is written too. If nothing reads standard error, so that it can't be written, the program ends without it 2 seconds later.

- A later call sets the time and the status again.
- Nothing is cleaned up as the program ends this way, and a file that was being written stays as it was.
- A [panic hook](panic.md#the-hook) has a time limit of its own.
- In a static library it panics, since a library can't end its host's process.

## In other languages

| | Calx |
| --- | --- |
| Java's `jstack`, `Thread.getAllStackTraces()`, `ThreadMXBean.dumpAllThreads` | `look`, then `traces`. Calx knows no owner of a lock, but the calls say which lock a thread waits for |
| Java's `Thread.getStackTrace()` on another thread | `look_at(id)` |
| Python's `faulthandler.dump_traceback(all_threads=True)`, `sys._current_frames()` | `look`, with C's functions too |
| Python's `faulthandler.dump_traceback_later(timeout, exit=True)` | `exit_in`, after a look |
| Go's `runtime.Stack(buf, true)`, which stops every goroutine | `look`, which holds each thread up by itself, for microseconds |

## In C

The runtime keeps a list of the threads it started, each in it from its start to its end, and a look holds the list's lock while it asks them ([runtime/calx_rt.c](../../runtime/calx_rt.c)). What it finds of a thread is in memory of its own, which a thread that ends leaves to the look. On Windows the lock is held for as long as one thread is stopped, and the program takes it before it ends itself, so it never ends with a thread stopped that the end needs. The looks are in [runtime/calx_stacks.c](../../runtime/calx_stacks.c), linked only into programs that use them: glibc's `backtrace` in a signal handler on Linux, with the frame pointers to get out of functions that have no unwind tables, the frame pointers on macOS, and `RtlVirtualUnwind` over the copied stack on Windows. Nothing there allocates with the runtime's allocator or C's until the calls are named. That's done by the reader of the line tables that panics use ([runtime/calx_trace.c](../../runtime/calx_trace.c)).

`std.stacks` is written in Calx over the runtime: [std/stacks.calx](../../std/stacks.calx).
