---
title: The calx command
description: Starting, checking, building, running, testing, replaying and formatting Calx programs, running code from the command line, serving a folder, the build modes, packages and calx.lock, and the object cache.
---

# The `calx` command

```sh
calx new hello                 # start a program: hello/hello.calx, with a test
calx check hello.calx          # check without building
calx run hello.calx            # build in debug mode and run
calx run hello.calx -- a b     # arguments after -- go to the program
calx hello.calx a b            # the same, as `python hello.py a b` is
calx build hello.calx -o hello # build an executable
calx build --release hello.calx
calx build --release --cpu x86-64-v2 hello.calx   # for a processor without AVX2
calx build --lib plugin.calx   # build a library, which a program opens while it runs
calx build --staticlib core.calx  # build a static library, which a C, C++, Rust or Swift program links
calx build --cdylib core.calx     # build a C-ABI shared library (.so, .dll + .lib, .dylib) and header
calx build --plugin mod.calx      # build a standalone C-ABI plugin (--safe-only by default, always with --fuel) with metadata
calx build --staticlib --target aarch64-ios core.calx  # the same for an iPhone, from a Mac
calx build --target wasm32 plugin.calx  # build a freestanding WebAssembly module (plugin.wasm)
calx build --target wasm32 --sealed --trust-package sdk plugin.calx  # the same, of source nobody has looked at
calx build --xcframework core.calx  # for an iPhone and the simulator, in an XCFramework Xcode links
calx test tool.calx           # run its @test functions, each in a process of its own
calx test --affected tool.calx  # only those a change since they last passed can matter to
calx replay crash.log         # say what a log holds
calx replay crash.log tool.calx  # run the program as it went when it wrote the log
calx eval "1 << 20"           # run code given on the command line, and print its value
calx fmt                       # format the .calx files here, in Calx's one format
calx serve                     # serve this folder's files at http://127.0.0.1:8000/
calx lsp                       # answer an editor: errors, completion and the rest
calx emit-c hello.calx         # print the C it compiles to
calx expand hello.calx         # print the code its attributes generate
calx effects hello.calx        # say what each function depends on, such as the clock or files
calx effects --contracts hello.calx  # say what each function can do: allocate, wait, copy, panic and so on
calx analyze hello.calx        # say where it takes memory, and which loops aren't vector code
calx version                   # print the version, the commit and the date
calx update                    # install the newest release
calx doctor                    # check that programs build and run, and say how to fix what doesn't
calx clean                     # remove the build cache
calx clean --keep-mb 1100      # keep 1100 MB of compiled files and of programs, used most recently
calx uninstall                 # remove Calx, its cache and its PATH entry
calx completions bash          # print completions for bash, zsh, fish or powershell
```

A program is its main file and the [modules](modules.md) it imports, its own and those of the [packages](#packages) its calx.toml lists. The command takes the main file. A [library](libraries.md) is the same, without a `main`.

Before it checks a program, each command runs the [attributes](attributes.md) the program's libraries define, and adds the code they generate. Their answers are cached, so they run again only when a declaration with an attribute on it, or an attribute's code, changes. `calx expand` prints that code, without checking the program.

## Options

| Option | Meaning |
| --- | --- |
| `--release` | Optimize. Without it, programs build in debug mode, which builds fastest |
| `--cpu LEVEL` | The processor a release build counts on: `x86-64-v2` for one without AVX2, and the others [below](#processor-levels). `--cpu=LEVEL` is the same |
| `--target TARGET` | The system to build for: the machine calx runs on by default, `wasm32`, `armv7-linux` for 32-bit Arm, or from a Mac `aarch64-ios` for an iPhone and `aarch64-ios-sim` for the simulator, and the others [below](#targets). `--target=TARGET` is the same |
| `--jobs N` | Use at most N processors, a number from 1 up: calx's own threads, the clangs a build runs at once, lld's threads and ThinLTO jobs, and the tests `calx test` runs at once. Otherwise all this process may use, which `taskset` on Linux and `start /affinity` on Windows limit. Fewer take less memory too. What it makes is the same either way. `--jobs=N` is the same, and so is [`CALX_JOBS`](#environment), which it sets for the programs calx runs |
| `-o PATH` | Where `build` writes the executable, or `emit-c` the C: a file for one module, a folder for several. Folders on the way are made if they aren't there. `build` defaults to the file's name in the current folder |
| `-l NAME` | Link the C library NAME, as an [`@link`](unsafe.md#linking-a-c-library) does: `-l mpv` for libmpv. `-lNAME` is the same |
| `-L FOLDER` | Look for C libraries in FOLDER too. `calx run`, `calx test` and `calx eval` start the program so it finds them there as well. `-LFOLDER` is the same |
| `--lib` | Build or check a [library](libraries.md): a `.dll` or `.so` with the functions marked `@export`, which a program opens while it runs. `calx run` doesn't take it |
| `--staticlib` | Build or check a [static library](embedding.md): a `.lib` on Windows or a `.a` elsewhere, with the runtime and the functions marked `@export_c`, which a program in another language links, and a C header for them beside it. Only `build`, `check` and `emit-c` take it |
| `--cdylib` | Build or check a [C-ABI shared library](embedding.md#shared-libraries-cdylib): a `.so` on Linux, `.dll` and `.lib` import library on Windows, or `.dylib` on macOS, with its own runtime, `@export_c` exports and a C header beside it. Only `build`, `check` and `emit-c` take it |
| `--plugin` | Build or check a [standalone C-ABI plugin](embedding.md#standalone-plugins-plugin) on top of `--cdylib`: enforces `--safe-only` by default, builds with `--fuel`, and exports `calx_plugin_info` metadata (`abi_version`, `trusted_required`, `fuel`, `calx_version`, symbol table, and the `bind` a host [gives its runtime through](../std/plugin.md#plugin-libraries)). Only `build`, `check` and `emit-c` take it |
| `--safe-only` | Forbid `unsafe` blocks, `unsafe fn`, `unsafe impl`, `extern`, raw pointer types and `extern "C" fn` / `unsafe fn` types outside `std` and blessed SDK glue modules |
| `--sealed` | Build source nobody has looked at, such as a plugin a player uploaded, without running any of it or reading files outside it. It has `--safe-only`'s rules, and refuses the source's own `@attribute` functions, `embed`, `[c]` table and git dependencies ([sealed builds](unsafe.md#sealed-builds-sealed)). Only `build`, `check`, `emit-c`, `effects`, `analyze` and `expand` take it |
| `--trust-package DIR` | With `--sealed`, trust the package in the folder DIR, the one its calx.toml is in, with what `--sealed` refuses. Repeatable; `--trust-package=DIR` is the same |
| `--allow-unsafe` | Permit `unsafe` and `extern` in a `--plugin` build, stamping `trusted_required = true` into `calx_plugin_info` when non-`std`, non-blessed code uses them |
| `--allow-unsafe-module MOD` | Bless module `MOD` (or any submodule `MOD.*`) as SDK ABI glue allowed to use `unsafe` and `extern` under `--safe-only`. Repeatable; `--allow-unsafe-module=MOD` is the same. A package's `calx.toml` can list the same under `[package]` as `allow_unsafe_modules = [...]` |
| `--fuel` | Count a tick at the end of each pass of a loop and the start of each function, so a [plugin's call](../std/plugin.md#fuel) stops when its budget runs out, and check the stack inside one. A build without it counts nothing. `--plugin` builds with it whether it's given or not, and its ticks count against the host's budget once the host [binds it](../std/plugin.md#plugin-libraries). `--lib`, `--staticlib`, `--cdylib` and `--target wasm32` don't take it |
| `--plugin-stack` | Check the [stack](../std/plugin.md#the-stack) at Calx function entry throughout a native host without counting ticks. `--fuel` and `--plugin` already include the check. `--lib`, `--staticlib`, `--cdylib` and `--target wasm32` don't take it |
| `--plugin-interrupt` | Poll a [host interrupt flag](../std/plugin.md#interrupting-native-calls) alongside native fuel checks. Requires `--plugin` |
| `--xcframework` | Build a static library for an iPhone and one for the iOS simulator, and put them in an [XCFramework](embedding.md#ios-and-swift) with the header and a module map, for an Xcode project or a Swift package to link. It takes a Mac with Xcode, and `build` and `check` take it |
| `--timings` | Print how long the front end, the C emitter, clang and the linker took, or that nothing had changed, so none of them ran ([fast builds](#fast-builds)) |
| `--verbose` | Print the clang and linker commands |
| `--no-line` | Leave `#line` directives out of the C |
| `--json` | Print errors as JSON lines on standard output, [for editors](#errors-for-editors). `calx test` gives its [results](#results-as-json) that way too, and `calx effects` what it finds |
| `--contracts` | With `calx effects`, say what each of the file's functions can do and through which calls, and what of its [contracts](contracts.md#what-was-checked-and-what-wasnt) was checked and what was assumed. `--json` gives a line of JSON for each |
| `--runtime` | With `calx effects` and no file, print what the compiler takes each of the runtime's functions to do |
| `--stdin` | Read the file's text from standard input, with the path naming it |

## Starting a program

```sh
calx new hello        # a folder hello, with hello.calx and a .gitignore
calx new tidy.calx    # one script
calx new .            # a program in this folder, named after it
```

`calx new hello` makes the folder `hello`, or uses it if it's there, and puts two files in it:

- `hello.calx`, a program that greets each of its arguments, or the world when it has none, with a `@test` for its one function. So `calx hello.calx Ada`, [`calx test hello.calx`](#testing) and `calx build hello.calx` each work at once, and the file shows the shape of a program to change into yours.
- `.gitignore`, which leaves out what `calx build` makes: `hello` on Linux, and `hello.exe` and `hello.pdb` on Windows. A `.gitignore` that's there is kept as it is.

The program is named after the folder, so `calx build` names the executable after it too. A character a shell would want quoted, such as a space, becomes `-` in the program's name: `calx new .` in a folder `my stuff` makes `my-stuff.calx`. `calx new` makes no repository, since the folder may be in one already; `git init` makes one.

A name ending in `.calx` makes just that file, starting with a `#!/usr/bin/env calx` line, and on Linux it's executable, so `./tidy.calx` runs it. Folders on the way are made.

`calx new` never overwrites: if the program's file is there, it says so, changes nothing, and exits with status 1.

## Running a file

`calx hello.calx a b` runs a program as `calx run hello.calx -- a b` does, the way `python hello.py a b` runs a script. Options for calx go before the file, and everything after it goes to the program untouched, so a program's own `--release` or `-o` reaches it:

```sh
calx tool.calx --release -o out.txt   # tool.calx gets --release, -o and out.txt
calx --release tool.calx input.txt    # built optimized; tool.calx gets input.txt
```

The program sees the file as its `argv[0]`, as a Python script sees `sys.argv[0]`, rather than the path of the program built from it, so [`std.env.program()`](../std/env.md) names it after the file, as `calx run` does too, and [`std.env.script()`](../std/env.md) gives its full path, as Python's `__file__` does. The options before the file are `--release`, `--cpu`, `--jobs`, `-l`, `-L`, `--timings` and `--verbose`. The file is one whose name ends in `.calx`, or any file that's there, for a script without the extension. A name that's neither a command nor a file is an error, with status 2, so `calx biuld x.calx` says so instead of running anything.

A first line that starts with `#!` is the system's, and the compiler skips it, so on Linux a program runs by its own name, as a shell or Python script does:

```sh
#!/usr/bin/env calx
```

```sh
chmod +x tool.calx
./tool.calx input.txt
```

`#!/usr/bin/env -S calx --release` builds it optimized. The program is built the first time and reused until it or the compiler changes, so a script starts in about the time its program takes to start, plus a few milliseconds for calx to check that nothing changed ([fast builds](#fast-builds)). Windows doesn't read `#!` lines: there, `calx tool.calx` runs it.

`calx run` stands for the program it runs. Its exit status is the program's, and on Windows, killing `calx run`, as a test runner stops one that ran too long, kills the program and every program it started, which `taskkill /T` can't reach once their parents have gone. A program that ends by itself leaves what it started running ([std.process](../std/process.md#when-this-program-ends)).

A program that [handles](../std/signal.md) Ctrl+C, SIGTERM or SIGHUP gets to, under `calx run` as when it's run on its own, so a server can close its connections and end what it started first (CLX-445):

- **On Linux**, `calx run` doesn't end at SIGINT, SIGTERM or SIGHUP while the program runs, but waits for it. The program has the terminal's Ctrl+C already, since the terminal sends it to the whole group. One sent with `kill` is passed on, since it may have been sent to `calx run` alone, as `kill <pid>` and `timeout` send it; one sent to the whole group, as `kill -TERM -<pgid>` and systemd send it, then reaches a program that handles it as one, unless it has taken the first in between. A program a signal ended ends `calx run` with the same signal, so a shell sees how the program ended.
- **On Windows**, `calx run` doesn't end at Ctrl+C or Ctrl+Break, which the program has too, as it's in the same console group. After the console closes, a logoff or a shutdown, it waits for the program until Windows' time is up.
- **On macOS**, `calx run` is the program, so every signal is the program's already.
- **`SIGKILL`**, or ending `calx run` any other way it can't handle, still ends the program with it.

## Testing

`calx test` runs the tests in a file: its functions marked `@test`. Each test runs in a process of its own, as many at once as there are processors, or as `--jobs` says, so a panic or a crash fails only that test. They're reported in the order they're written, each as soon as those before it are done:

```calx
fn double(x: i32) -> i32 {
    return x * 2
}

@test
fn doubles() {
    assert(double(21) == 42)
}

@test
fn reads_a_number() ! String {
    let n = i32.parse("12") else {
        fail "not a number"
    }
    assert(double(n) == 24, "12 doubled is {double(n)}")
}

fn half(n: i32) -> i32 ! Error {
    if n % 2 != 0 {
        fail "{n} is odd"
    }
    return n / 2
}

@test
fn halves() ! Error {
    assert(try half(double(3)) == 3)
}

fn main() {
    println("{double(4)}")    // out: 8
}
```

```text
$ calx test tool.calx
ok    doubles
ok    reads_a_number
ok    halves
3 passed, 0 failed (0.02 s)
```

That's what it prints to a pipe or a file. In a terminal, each test starts with a green `✓` or a red `✗` and says how long it took, a status line names a test that's taking a while, and one that panicked says so ([in a terminal](#in-a-terminal)).

- A test takes nothing and returns nothing. It fails by panicking, which is what a failed `assert` does, or by failing with an error, as a `main` can: `fn reads_a_number() ! String`, or `fn halves() ! Error`, which can `try` calls that fail with any error that can be shown ([`Error`](errors.md#error)).
- What a test prints is shown only if it fails, under its name, with its panic or its error and where it happened.
- Names after the file run only the tests whose names hold one of them: `calx test tool.calx parse` runs `parses_ints` and `parse_errors`.
- `calx test` exits with 0 when every test passed, and 1 otherwise, or if the file has no tests.
- The file needn't have a `main`. If it does, `calx run` runs that, and `calx test` runs the tests instead. The tests are checked with the rest of the program, so a test that no longer compiles is an error under `calx run` too.
- The tests are the file's own. A test in a module the file imports runs when that module's file is tested.
- `--release` builds the tests optimized, for tests that do a lot of work.
- Each test is the built program run with a first argument naming it, which the runtime takes out, so `args()` in a test is empty. Run alone, the built program lists its tests.

| Option of `calx test` | Does |
| --- | --- |
| `--seed N` | Makes the inputs of [`std.check`](../std/check.md) and the random orders of [`std.schedule`](../std/schedule.md) from another seed. `--seed random` takes one from the system, and a failure says which |
| `--inputs N` | Tries each property with N inputs, and N random orders |
| `--replay INPUT` | Runs one test with the input, the steps or the order that a failure printed. The test is named after the file |
| `--save` | Keeps what fails in `FILE.cases` beside the file, a line for each. It's tried first from then on, with or without `--save` |
| `--affected` | Runs only the tests that a change since they last passed [can matter to](#only-what-a-change-can-matter-to) |
| `--all` | Runs every test, and says if `--affected` would have left out one that failed |
| `--explain` | With either, says why each test runs or doesn't |
| `--no-cache` | With either, neither uses nor keeps what earlier runs found. What was compiled is still reused, since the same C compiles to the same thing |
| `--workers N` | Runs each test's `parallel for` loops on N workers |
| `--compare` | Runs each test [four ways](#the-same-every-way), and says where they differ |
| `--timeout N` | Ends a test that's still running after N seconds, which fails, with what it wrote until then. Without it a test may take as long as it likes |

A [property](../std/check.md) is a test like the others, so each `calx test` runs it, and needs no option of its own.

A test that ends the program itself, with `std.process.exit`, fails, also with the status 0, since the rest of it never ran.

A test that fails for an input says how to run it again:

```text
    to run it again: calx test tool.calx small_holds --replay 1-1lie859hzamce-49
```

The command has the options that matter to how the test runs: `--release`, `--fuel`, `--plugin-stack`, `--cpu`, `-l`, `-L` and `--workers`. A file whose name has a space, a quote or another character that a shell reads as its own is quoted so that PowerShell and `sh` both read the name as it is, and it's from the folder `calx` ran in.

### Only what a change can matter to

```text
$ calx test tool.calx --affected --explain
skip  doubles: it passed with all it uses as it is now
run   halves: `half` changed
run   reads_settings: it always runs, as it can use files (`std.fs.read_text`)
ok    halves
ok    reads_settings
2 passed, 0 failed, 1 unchanged (0.02 s)
```

For each test, `calx` makes a fingerprint of all the code it can reach: the functions, through calls, closures, interfaces and function values, the types, constants and generated code they use, the compiler, the runtime, the options, and the variables whose names start with `CALX_`. A test that passed with the same fingerprint isn't run again. The whole program is still checked, and errors and warnings are the ones `calx test` gives, also those of clang and the linker, and even if no test runs.

- A test that can use anything from outside always runs: the clock, files, the network, the environment, other processes, threads, `Global`s, C code of the program's own, an address as a number (`addr()`), or the commit and the time that [`std.build_info`](../std/build-info.md) gives. [`calx effects`](#what-a-function-depends-on) says why.
- C that a program or its packages compile, its headers and options, and the libraries it links count as one: a change to any of them runs each test that can call C. That's also what a new version of a package in `calx.lock` does. A library that's the system's own, such as `m` or `pthread`, isn't looked at unless a folder given with `-L` has one of that name, and one that `calx` can't find makes those tests run each time.
- A function that an edit moved to another line counts as changed, since the line is part of what it says when it panics.
- `unsafe` code that reads what Calx gives no meaning to, such as a pointer's bytes through `cast` or memory that was never written, isn't seen as using anything from outside, so a test whose result hangs on that can be left out.
- Everything counts as changed when the record of earlier runs is missing, damaged or another version's. A test that failed, or that was stopped, runs again.
- The last eight fingerprints each test passed with are kept in the [cache](#fast-builds), so going back to an earlier version runs nothing either. Each file has a record for debug and one for `--release`, and others with `--fuel`. Up to 2048 records and 256 MB are kept, or as many megabytes as `CALX_CACHE_MB` says, and those used longest ago go first. `calx clean` removes them all.
- Two runs of one file at a time are fine. Each keeps what it found once it's done, whole, so the record is of the one that ended last, and what only the other ran counts as not having run.
- A test that fails now and then without using anything from outside can't be told from one that passes. `--all` runs everything, so it's the one for CI.

### The same every way

`--compare` runs each test in debug and in release, each with one worker and with as many as there are processors, but at least four, and compares how it ended and what it printed. The first line that differs is shown:

```text
$ calx test tool.calx --compare
ok    doubles
DIFF  times_itself: line 1
    debug with 1 worker: 113111829814700
    debug with 16 workers: 113111945327100
1 passed, 0 failed, 1 differ
```

A test that prints the time differs, as it should. One that doesn't, and differs, has found a mistake: in `unsafe` code, in C it calls, or in Calx. The calls that led to a panic aren't compared, since a release build has inlined some of them, and neither is where `std.check` says a property is, which it finds by those calls. That goes for any line a failing test writes that ends the same way, with `, at` and a `.calx` file and its line. A [property](../std/check.md) gets the same inputs each way. The tests have nothing to read on standard input. The comparison ignores the build and worker options in a command that reruns a failure.

### Results as JSON

With `--json`, `calx test` prints an object for each test, and then one with the totals:

```json
{"schema":1,"file":"tool.calx","test":"doubles","result":"passed","status":0,"ms":19.1,"output":""}
{"schema":1,"file":"tool.calx","test":"small_holds","result":"failed","status":101,"ms":20.4,"says":"`small` is false","at":"tool.calx:9:4","input":"n = 77","seed":"7","again":"calx test tool.calx small_holds --replay 1-1lie859hzamce-49","output":"..."}
{"schema":1,"passed":1,"failed":1,"unchanged":0,"ms":67.5}
```

| Field | Holds |
| --- | --- |
| `schema` | 1. It goes up when a field changes its meaning, and new ones can come without that |
| `file`, `test` | The file, as it was given, and the test's name |
| `result` | `passed`, `failed`, `unchanged` for a test `--affected` left out, or `differs` with `--compare` |
| `status`, `ms`, `output` | How its program ended, how long it took, and all it wrote |
| `output_bytes` | What it wrote in hexadecimal, if that isn't UTF-8. `output` then has U+FFFD for each byte that's none |
| `timeout` | `true` for one that was ended after `--timeout` |
| `says`, `at` | For a test that failed, what's wrong, and the file, line and column, if it said |
| `input` | The input, the steps or the order that failed, for one of `std.check`, `std.model` or `std.schedule` |
| `seed` | What the inputs were made from, for one of `std.check` or random orders. It's text, as it can be more than a JSON number holds exactly |
| `again` | The command that runs it again as it failed |
| `affected`, `why`, `fingerprint` | With `--affected` and `--all`, whether a change can matter to it, why, and the code and all else it was run with |
| `line`, `first`, `second` | For one that `differs`, which line, and for two of the ways the `way` it ran and what it `gives` there |

If the program has errors, they're printed [as for an editor](#errors-for-editors) instead. Errors from the C compiler and the linker are plain text.

## Playing a log

A program that asks for the time, its input and the rest of the outside through a [`Tape`](../std/replay.md) can write down what it was told, and be run again as it went. `calx replay` says what such a log holds, and where two of them first differ:

```text
$ calx replay crash.log
crash.log holds 9 events
  password  1
  luck      4
  sum       4
game: dice
log: crash.log
panic: assertion failed: turn 3 went wrong
panic_at: game.calx:21:9
$ calx replay crash.log yesterday.log
they differ at event 3:
  crash.log: `luck` 2
  yesterday.log: `luck` 6
```

With a program after the log, it runs the program, which plays the log if it was written by [`recorded`](../std/replay.md#from-the-command-line), and says whether it still does the same:

```text
$ calx replay crash.log game.calx
panic at game.calx:21:9: assertion failed: turn 3 went wrong
...
the same: 9 events, and the same panic, `assertion failed: turn 3 went wrong`
```

A log that a test wrote knows its name, so `calx replay failed.log tests.calx` runs that test, and a name after the file runs another, which then plays the log. It takes the whole name. Nothing is written over the log that's played. `--release` builds the program optimized, and arguments after `--` go to it. `--json` prints the answer as a line of JSON.

It exits with 0 if everything was the same, the panic and where it was with it, 1 if something differs, as when two logs were given and their `about` does, 2 if it was asked wrong or can't read a file, and 3 if it can't tell: the log is damaged or of another version, or the program doesn't build or never asked for it. Ctrl+C stops the program too. In a terminal, a signal sent to `calx replay` alone ends `calx test` but can leave the test it runs going.

## What a function depends on

`calx effects` lists what each function of a file can depend on besides its arguments, and the calls that lead there:

```text
$ calx effects tool.calx
tick  files: size > std.fs.read_text
size  files: std.fs.read_text
main  files: tick > size > std.fs.read_text
```

With `--json` each is an object, `{"schema":1,"function":"tick","line":4,"known":true,"effects":[{"effect":"files","through":"size > std.fs.read_text"}]}`. `known` is false for a generic function that nothing in the program uses.

[`@deterministic`](attributes.md#effects) makes such a line an error for a function that should have none.

## Running code from the command line

`calx eval` runs code given as one argument, as `python -c` does, and prints the value of its last statement, if it has one:

```sh
$ calx eval "1 << 20"
1048576
$ calx eval "let x = 3; x * x"
9
$ calx eval '"a,b;c".split(";")'
[a,b, c]
$ calx eval 'for i in 0..3 { print("{i} ") }'
0 1 2
$ calx eval "env.args()" -- one "two words"
[one, two words]
$ calx eval 'hex(hash.sha256("abc".to_bytes())); import std.bytes.{hex}'
ba7816bf8f01cfea414140de5dae2223b00361a396177a9cb410ff61f20015ad
```

- The code is the body of a `main`. Statements are split at line breaks and at `;`s outside strings and brackets, and an `import` among them goes before the `main`, wherever it's written.
- A standard module the code names is imported for it: `math.`, `env.`, `hash.` or `json.` brings in `std.math`, `std.env`, `std.hash` or `std.json`. A function on its own, as `hex`, needs its `import`. A variable named as a module, as `let path = ...`, is the variable.
- The last statement is printed as `"{value}"` prints it. If it has no value, such as a loop or a call that returns nothing, it just runs.
- Arguments after `--` are the program's, which `env.args()` gives. `--release` before the code builds it optimized.
- An error names the line of the program `calx eval` built, which is shown with it. Like any program, the code is built once and reused while it's the same, so running it again starts at once.

## Formatting

```sh
calx fmt                    # format every .calx file in this folder and the folders in it
calx fmt tool.calx lib      # format tool.calx, and the .calx files under lib
calx fmt --check            # say which files aren't formatted, and change nothing
calx fmt --stdin < a.calx   # print standard input formatted, for editors
```

Calx has one format, with no settings, so code reads the same wherever it's from. `calx fmt`:

- indents four spaces for each bracket a line is inside, counting the brackets one line opens once, and once more for a line that goes on with the statement before it, after an operator such as `+`, `and` or `=`. A line that starts by closing a bracket lines up with the line that opened it. The block of an `if`, `while`, `for` or `match` whose condition goes on over lines opens at the statement's level, as in Go: its lines are one in, as the condition's are, and its `}` lines up with the `if`;
- puts one space after `,`, `;` and `:`, and around `=`, `->`, `=>` and binary operators, and none inside `()` and `[]`, before `,` and `:`, or around `.`. Braces get a space inside, as in `Point { x: 1 }`, except `{}` and an import's list, `std.fs.{read, write}`;
- spaces `a < b` but not `List<i32>`, from what the parser read each `<` and `>` as. Where the space is part of the meaning, as before a `(` that calls or a `?` that makes a type optional, it stays as it was;
- keeps line breaks where they are, since a line break ends a statement, and keeps at most one blank line in a row, with none just inside a block or at the ends of the file;
- keeps comments as they're written, apart from spaces at their ends, and a comment after code keeps its column, so comments that line up stay lined up;
- ends each line with `\n`, with no spaces before it, and the file with one.

It doesn't wrap long lines or join short ones, and a string that spans lines keeps its lines, since they're its text.

It checks what it writes: the result must have the same tokens and comments, with the same statement ends and operators, and formatting it again must change nothing. A file that doesn't parse, or that fails the check, is left as it was, with the error on standard error, and `calx fmt` exits with status 1. `--check` exits with status 1 when a file isn't formatted, for CI. Folders whose names start with `.` are skipped. Format Document in VS Code runs it too ([editor support](editors.md)).

## Serving a folder

`calx serve` serves a folder's files over HTTP, as `python -m http.server` does, until Ctrl+C stops it:

```sh
calx serve                  # this folder, at http://127.0.0.1:8000/
calx serve site             # the folder site
calx serve --port 9000      # on port 9000; 0 lets the system pick one
calx serve --bind ""        # on every address, so other machines can reach it
```

```text
$ calx serve site
Serving HTTP on 127.0.0.1 port 8000 (http://127.0.0.1:8000/) ...
127.0.0.1 - - [08/Nov/2026 12:55:25] "GET / HTTP/1.1" 200 -
127.0.0.1 - - [08/Nov/2026 12:55:25] "GET /style.css HTTP/1.1" 200 -
```

- A folder's `index.html` or `index.htm` is served for it, and a folder without one gets a page listing what's in it. The rest is as [std.http.server](../std/http-server.md#serving-a-folder)'s `serve_dir` serves it, which is what `calx serve` runs.
- It listens on `127.0.0.1` unless `--bind` (`-b`) gives another address, so only this machine reaches it, and Windows' firewall doesn't ask about it. Python listens on every address unless it's told otherwise. On every address, the firewall asks once, not again after each Calx update, since the program that serves always starts from the same path, `calx-serve.exe` in the cache ([Windows Firewall](#windows-firewall)).
- `--port` (`-p`) gives the port. Without it, `calx serve` takes 8000, or the next free one up to 8010 if 8000 is taken, and says which on its first line. A port that's given and taken is an error.
- Each request is logged to standard error, as Python logs it.
- The program that serves is built the first time, optimized, and reused after that, so it starts at once.
- `calx serve` exits with status 2 for arguments it can't use, and 1 for a folder that isn't there or a port it can't listen on.

## Finding what costs time

`calx analyze` says what a program's code will cost before it runs: where it takes memory, where a large struct is copied without a `.copy()` in sight, which loops didn't become vector code and why, waits between threads that could go, locks that are taken in two orders, and functions with large stack frames. It builds nothing and changes nothing.

```sh
calx analyze frame.calx            # the program's own code
calx analyze --all frame.calx      # std's, its packages' and what its attributes generate too
calx analyze --cpu x86-64-v2 frame.calx
calx analyze --json frame.calx     # one JSON object, for other tools
```

```calx
// frame.calx: how bright each pixel of a picture of 4 bytes a pixel is.
fn brightness(px: List<u8>) -> List<u8> {
    var out: List<u8> = []
    for i in 0usize..px.len() / 4 {
        let at = i * 4
        out.push(px[at + 1])
    }
    return out
}

fn main() {
    let px: List<u8> = [90; 64]
    println("{brightness(px).len()}")    // out: 16
}
```

```text
frame.calx:4:5: loop: no vectors: each pass calls a function that isn't inlined [static]
frame.calx:6:9: allocation: takes more memory as it grows; `reserve` room first where the number is known, on each pass of a loop [static]
frame.calx:12:24: allocation: makes a list [static]

2 allocations, 0 implicit copies, 1 loop without vectors, 0 waits that could go, 0 large stack frames
Of 1 loop with no loop inside, 0 became vectors, 0 use them already and 0 left no loop behind.
The largest stack frame is 120 bytes. Loops and frames are clang's for x86-64-v3 without ThinLTO, which may do better.
```

| Finding | Is |
| --- | --- |
| `allocation` | What takes memory: a list or a string made, one that grows, a value put into text, a value copied as asked, a box. It says so when it's in a loop, or in a function a loop calls |
| `copy` | A value of 64 bytes or more that's copied whole, as when it's passed to an `own` parameter, returned, or put into a list or a struct: moving one copies its bytes too. And a `str`, or a part of text or a list, that's kept, whose copy takes memory |
| `loop` | A loop with no loop inside it that clang left without vectors, with clang's reason in Calx's words. A loop that's written with [vector types](simd.md) isn't one |
| `synchronization` | A queue whose ends are both used by one thread, a thread that's joined as soon as it's started, a `parallel for` over a few turns, or an atomic number changed on each pass of a loop that doesn't use what it was |
| `lock-order` | [Locks](../std/sync.md#locks), or [`Global`](../std/memory.md)s, that are taken in one order in one place and in another order in another, so two threads could wait for each other for ever |
| `lock-limit` | The search reached a limit. There may be more lock orders or longer cycles |
| `stack` | A function whose frame is 4 KB or more |

- **Each finding says what it's based on.** `static` is read from the code: the C has the call, clang said so, or both orders of two locks are there. It doesn't say that a run ever gets to it. `guess` is a rule of thumb, as all of `synchronization` is, since the program knows more than the compiler.
- **It isn't a list of mistakes.** Most allocations are what a program needs. Look at those on each pass of a loop that runs often. What isn't listed is memory the runtime keeps for itself: what `println` puts text together in, and what a `parallel for` starts its threads with.
- **Loops and frames are those of a release build** for the processor `--cpu` says, compiled a file at a time. A release build's [ThinLTO](#build-modes) can still inline a call from another module and make vectors of a loop that has none here, and so can a profile given with `CALX_PGO`, which isn't used here. How large a frame is depends on the version of clang too.
- **The order of locks goes through calls**, to what each function takes while its caller holds something, and into a task that `Thread.spawn` is given. The finding names every place in the cycle:

  ```text
  main.calx:13:22: lock-order: `files` is taken here with `disk` held since main.calx:12:22, but `disk` is taken at main.calx:6:22 with `files` held since main.calx:5:22: two threads could wait for each other for ever [static]
  ```

  It's `static` where one function has both orders, itself or through its calls, or where they're of `Global`s. It's a `guess` where all it knows is that two functions take the same two fields of a type, since each may be given another value of it.
  The search follows an iterator's `next`, a local guard's `drop` at scope exit, and a `Held` passed to an `own` parameter. For a call unwrapped with `!`, `try`, or `let ... else`, it looks at locks kept on success. An explicit `fail` or `return none` cannot reach that point.
- **The search has limits.** It keeps up to 1,000 acquisitions and 1,000 orders per function, 4,096 orders across functions for globals and another 4,096 for fields. It looks for cycles of up to 16 locks. A `lock-limit` finding in text and JSON says if it cut the search short. Through a function that calls itself, or functions that call each other, it goes round once, and gives no `lock-limit` for what a later time round would add.
- **Two locks that are only ever taken with a third one held** can't wait for each other, but are a cycle here, as they are in a debug build.
- **It says nothing about a lock it can't name**, so no finding doesn't mean no cycle. It knows a lock by the variable or the parameter it's in and the fields to it, and past `share()`. It can't tell which one it is in a list or a map, or in what a function gives back, and it doesn't see what a `dyn` value, a function value, or a function of std or a package runs, or that a lock is held when its `Held` isn't in a variable of its own. Where an `if` or a `match` decides which of two values' locks comes first, it takes that to be on purpose. It knows that a `try_take` got nothing where the code compares it with `none` or takes it apart, but not by a `bool` kept from that. A [debug build](../std/sync.md#locks) doesn't have to know: it looks at the locks that are taken as the program runs, and at `Global`s after `check_globals()`, but only on the ways a run goes.
- `--json` gives one object: `schema`, which is 1 and changes if a field's meaning does; `tool`; `input`; `cpu`; `lto`, which is `false`; `loops`, how many there are with no loop inside, and how many of those became vectors, use them already or left no loop; `most_stack`; and `findings`. Each finding has `kind`, `basis`, `name`, the function it's in, `message`, `file` and `range`, as [an error's](#errors-for-editors) are, and `values`: `bytes`, `elements`, `loops`, how many loops it's in, `cycle`, or clang's own `reason` and text. `cycle` has an object for each lock in a `lock-order`: `takes`, the lock, `at`, where, `holds`, the one that's held then, `since`, where that was taken, and `call`, the call that comes to `at`, if there's one between.
- It exits with status 0 whatever it finds, 1 if the program has errors, and 2 for options it doesn't take, such as `--lib`, `-o` or another system's `--target`.

## Exit status

| Status | When |
| --- | --- |
| 0 | Success |
| 1 | The program has errors, or building it failed |
| 2 | The command line is wrong, such as a name that's neither a command nor a file to run |
| 1 | `calx test`: a test failed, no test's name held one of the names given, or the file has no tests |
| 3 | [`calx replay`](#playing-a-log): it can't tell whether it's the same |
| *the code's* | `calx eval` exits with the status of the program its code became, or 1 if the code has errors |
| *the program's* | `calx run`, and `calx file.calx`, exit with the program's status: 0, 101 after a [panic](printing.md#panics), or 102 when a debug build finds memory that was never freed |

## In a terminal

What `calx` prints to a pipe or a file is plain text, the same bytes whatever the terminal, so scripts, tests and editors read it as they always have. In a terminal someone's watching, it's easier to read (CLX-250):

- **Colour and marks.** Lines that report something start with a green `✓`, a yellow `!` or a red `✗`: `calx test`'s tests, `calx doctor`'s checks, the files `calx fmt` formats. Names, commands and numbers are in Calx's amber, and what's secondary, such as how long something took, is grey.
- **The dither.** Bars, headings and the mark are drawn with the shade characters `░ ▒ ▓ █`, a quarter, a half, three quarters and all of a cell in ink. Headings are amber chips that fade out into the background, `start ▓▒░`, and results are bands that fade in and out, such as `calx doctor`'s `░▒▓ ✓ Everything works ▓▒░`.
- **The mark.** `calx help`, `calx doctor`, `calx version` and the install scripts start with Calx's mark, drawn in shaded cells, seven rows of 22. The install scripts dissolve it in, each cell fading up in the order a Bayer matrix gives.
- **A status line while it works.** A build, a test that's still running, or `calx doctor`'s builds draw a line on standard error that says what they're doing, `░▒▓█░░░░  Compiling the runtime, once for this toolchain and mode`, with a comet of dither that sweeps to and fro, and the time so far once a second has passed. They take it away when they're done. It appears only after a quarter of a second, so a quick build draws nothing. While tests run, a bar shows how many have finished.
- **Saying what it did.** `calx build` ends with `✓ Built hello.exe  release · 82 KB · in 541 ms`, `calx check` with `✓ No errors in hello.calx`, and `calx fmt` with how many files it formatted. Each test says how long it took, with the times in a column, and a test that [panicked](printing.md#panics) says so; the tally is a bar of green into red, the passes and the failures. Errors have the line's number in a gutter beside it. `calx new` draws the files it made as a tree, with the commands to go on with.
- **Laid out for reading.** `calx help` groups the commands under headings, each with what it takes and what it does, wrapped to the terminal's width. `calx doctor` groups its checks under headings too, each a row with a label, what it found and, in grey, where; a check that takes a while shows a scanner in its row. `calx version` says which commit and platform it is, and where.
- **Progress for downloads.** [`calx update`](#updating) and the [install scripts](../guide/install.md) draw a bar for each download, with how much has come and how fast, and a scanner while the toolchain unpacks.

It's plain, with no colour or status lines, when standard output (or for status lines, standard error) isn't a terminal, and when `NO_COLOR` is set to anything, or `TERM` is `dumb`. With `CI` set there's colour in a terminal, but no status lines. `CLICOLOR_FORCE=1`, or `FORCE_COLOR` set to anything but `0`, turns the terminal's look on even into a pipe, for a recording; `COLUMNS` then says how wide to draw. On Windows, calx turns on the console's ANSI colours and UTF-8 itself; a console too old to take ANSI codes counts as no terminal. The amber is 24-bit colour where the terminal takes it (every Windows console that takes ANSI codes does, and elsewhere `COLORTERM=truecolor` says so), the nearest in the 256-colour palette where `TERM` names one, and yellow otherwise.

`calx help` prints its help on standard output. `calx` with no command, or with a command line it can't use, prints it on standard error and exits with status 2.

## Build modes

Both modes keep every check: bounds checks, division by zero, and Java's integer and float semantics. They differ in how much clang optimizes, and in one check of the compiler itself.

| Mode | clang flags | For |
| --- | --- | --- |
| debug (the default) | `-O0 -DCX_DEBUG` | Fast builds while you work |
| release | `-O3 -march=x86-64-v3 -flto=thin` | Speed |

The `-march` is the [processor level](#processor-levels), which `--cpu` changes.

Release builds use `-O3`, the level Rust's release builds use, since it's the one that specializes a loop for each value of a test that doesn't change inside it, such as which layout a palette has (D89). In both modes the C is compiled with `-std=gnu17 -fwrapv -ffp-contract=off -fno-math-errno -gline-tables-only -ffunction-sections -fdata-sections`. `-fwrapv` and `-ffp-contract=off` are part of Calx's semantics: without them C wouldn't wrap on overflow or round every float operation as Java does ([integers](integers.md), [floats](floats.md)).

Release builds also optimize the program as a whole when it links, with ThinLTO (D99). Modules are in C files of their own, or a few in one, so without it a call from one file to another could never be inlined, however small the function: a loop that adds vectors from another module ran 4.6 times faster with it, and one that packs block positions 7.6 times. The runtime's functions inline the same way. lld does this, so it needs lld next to clang or on `PATH`; with another linker, each file is optimized alone. Since clang can then see that a call to a function in another module has no side effects, a benchmark should pass what it measures through [`std.hint.black_box`](../std/hint.md).

A program carries only what it can reach. Each function and each piece of data is in a section of its own, and the link drops every section nothing reaches, with `/OPT:REF` on Windows and `--gc-sections` on Linux. So a table a module [embeds](variables.md#file-constants) is in a program only if a function the program calls reads it ([CLX-249](https://acta.aaenz.no/aaen-studios/clx#CLX-249)). Before this, on Windows, lld-link kept everything, since the PDB turns its default to `/OPT:NOREF`. Release builds were measured on Windows; build times didn't change:

| Program | Before | Now |
| --- | --- | --- |
| Printing `hi` | 544 KB | 170 KB |
| Using std.regex | 1,223 KB | 817 KB |
| Using std.regex, debug | 1,170 KB | 940 KB |

In debug builds the runtime checks memory: a block freed twice or with the wrong size stops the program, and a program that ends with blocks still allocated says so. Either way it exits with status 102. The compiler frees every value exactly once ([ownership](ownership.md#in-c)), so that's a bug in Calx, worth reporting. Release builds don't check, and use Calx's own allocator, which is faster than the system's.

With `CALX_LEAKS=1` in its environment, a debug build also keeps where each block was allocated. A program that ends with blocks still allocated then writes each one's size and the Calx calls that allocated it, as a [panic's trace](printing.md#panics) does, oldest first and up to 20 (CLX-261):

```
calx: 1 allocation was never freed; this is a bug in calx, please report it
a block of 48 bytes, allocated
	at game.load(game.calx:12)
	at game.main(game.calx:30)
```

Keeping them takes a lock and a look at the stack for each allocation. On Calcite's play test, which starts and stops servers on many threads for 83 s, that made no difference to how long it took. Without the variable, the report says how to turn it on.

Both modes have line tables, which don't change the generated code, so a debugger or profiler shows Calx source lines. On Windows they're in a PDB next to the executable in the cache, which the executable records.

On Windows, a release builds with the toolchain it carries in `toolchain\` ([install](../guide/install.md#clang)): clang and lld from LLVM, with mingw-w64's headers and libraries, so programs use the UCRT, the C runtime DLL every Windows from 10 on has, in both modes. They run as fast as with Visual Studio's C runtime: on the [tick benchmark](../benchmarks.md), 18.6 ms a tick on one worker and 2.45 ms on 24, against 18.8 ms and 2.47 ms. With a clang that builds with Visual Studio's C runtime instead, such as one from LLVM's installer, debug builds use its DLL, since linking the static one puts its debug information into every PDB and doubles the link time, and release builds link it statically.

## Processor levels

A release build counts on its processor having the instructions of a level: by default x86-64-v3, with AVX2, as most x86 processors made since 2015 have; the M1's, which every Apple Silicon Mac has, on macOS; and ARMv8.2 on Arm Linux and Windows. A program built so stops with an illegal instruction on a processor without them, and some VPS processors and older home servers have no AVX2. `--cpu`, or `CALX_CPU`, picks an older level, so the program runs there (CLX-381):

```sh
calx build --release --cpu x86-64-v2 server.calx
```

| Target | Levels |
| --- | --- |
| x86-64 | `x86-64`, any 64-bit processor; `x86-64-v2`, with SSE4.2 and POPCNT, as nearly every one since 2009 has; `x86-64-v3`, the default, with AVX2; and `x86-64-v4`, with AVX-512 |
| Arm Linux and Windows | `armv8-a`, any Arm64 processor, the Raspberry Pi 4's too; and `armv8.2-a`, the default |
| macOS, and the iOS simulator | `apple-m1`, the default |
| iOS | `apple-a12`, the default, which every iPhone that runs iOS 18 has |
| 32-bit Arm Linux (`armv7-linux`) | `armv7-a`, the default, with NEON |
| WebAssembly (`wasm32`) | `generic` (the default) or `mvp` |

The program gives the same output at every level. Where the runtime has AVX2 code, either it asks the processor as the program runs, as the hashes, Adler-32 and the CRCs do, so a build for an older level still takes it on a processor that has it, or it has SSE2 code that a build without AVX2 takes, as `find`, zstd's encoder and JPEG's writer do, which are slower there. A level is part of every key in the [object cache](#fast-builds), so builds for two levels never share a compiled file. A level another target has, such as `x86-64-v2` on Arm64, is an error, as is one that isn't a level, and so is either in `CALX_CPU`. A debug build counts on nothing past the architecture, whatever the level, but still checks it. `--verbose` shows the `-march` the build passes, and `calx doctor` the level release builds count on.

A program built for `x86-64-v4` runs only on processors with AVX-512. The runtime has no AVX-512 code of its own, so only the loops clang vectorizes can gain from it.

## Building with a profile

A release build can be told how often each branch of the program goes each way, which clang uses to lay out code and to decide what to inline. Build it to count, run it on work like the real thing, merge what the runs counted, and build it again (profile-guided optimization):

```sh
CALX_PGO=generate calx build --release app.calx -o app-counting
LLVM_PROFILE_FILE=app-%p.profraw ./app-counting        # its usual work
llvm-profdata merge -o app.profdata app-*.profraw
CALX_PGO=app.profdata calx build --release app.calx -o app
```

- **A profile goes out of date.** clang matches a function to its counts by its name and the shape of its branches, and builds one that doesn't match as if there were no profile, without a word. Calx says how many functions of the program changed since the profile was made, or that the profile has nothing of the program's `main`, as when it's another program's, was made by `calx test`, or the file has another name now. The build still succeeds. It can't say which functions are new, since a profile has nothing of functions the program never calls either. It says nothing of changes in a package's C, or that a profile is another program's for a library or `calx test`, which have no `main`.
- **Counting takes a part of clang that not every toolchain has**, its profile runtime, and `llvm-profdata` comes with LLVM. The toolchain Calx carries on Windows has neither, so there `CALX_PGO=generate` is an error that says which file is missing. A clang that has it can be named in `CALX_CC`. Building with a profile takes nothing more, but it must be one the same major version of LLVM or an older one merged.
- **It's for releases alone.** A debug build takes no notice of `CALX_PGO`.
- **Without a profile, say it in the code**: [`@cold`, `@inline` and `@noinline`](attributes.md) mark what seldom runs and what belongs where it's called. Panics are cold already.

## Targets

A target is the system and processor a build is for. Without `--target`, calx builds for the machine it runs on. `--target` names another, by its Calx name or by the triple Rust and LLVM give it, and `--target=NAME` is the same (CLX-409):

```sh
calx build --target wasm32 plugin.calx                     # freestanding .wasm module, from any host
calx check --target wasm32 plugin.calx                     # check against wasm32 rules without linking
calx build --staticlib --target aarch64-ios core.calx      # for an iPhone, from a Mac
calx build --staticlib --target aarch64-ios-sim core.calx  # for the iOS simulator
calx build --release --target armv7-linux server.calx      # a static program for 32-bit Arm Linux
```

| Target | Also named | Built from |
| --- | --- | --- |
| `x86_64-windows` | `x86_64-pc-windows-msvc`, `x86_64-pc-windows-gnu` | Windows on x64 |
| `aarch64-windows` | `aarch64-pc-windows-msvc`, `aarch64-pc-windows-gnullvm` | Windows on Arm64 |
| `x86_64-linux` | `x86_64-unknown-linux-gnu` | Linux on x64 |
| `aarch64-linux` | `aarch64-unknown-linux-gnu` | Linux on Arm64 |
| `aarch64-macos` | `aarch64-apple-darwin`, `arm64-apple-macos` | a Mac with Apple Silicon |
| `aarch64-ios` | `aarch64-apple-ios`, `arm64-apple-ios` | a Mac with Xcode |
| `aarch64-ios-sim` | `aarch64-apple-ios-sim`, `arm64-apple-ios-simulator` | a Mac with Xcode |
| `armv7-linux` | `armv7-unknown-linux-musleabihf` | any host with [musl for it](#32-bit-arm-linux-armv7-linux) |
| `wasm32` | `wasm32-unknown-unknown` | any host with clang and `wasm-ld` |

Every calx builds for the machine it runs on, for `wasm32`, and for `armv7-linux` given a C library for it, and a Mac builds for iOS too, an iPhone or the simulator, with the SDKs Xcode installs, which `xcrun` finds. A build for any other native system needs that system's C library and SDK, which nothing gives calx yet, so it's an error that says where to build instead: build for Linux on Arm64 on an Arm64 Linux machine, for one. A name that isn't a target is an error too.

What's built for another system runs there, so with another target `run`, `test` and `eval` are errors, and `build`, `check` and `emit-c` work. `run` works too where [`CALX_RUNNER`](#environment) names a program that starts it, such as an emulator. iOS lets an app open no library it didn't come with, so `--lib` is an error for it, and an app links Calx as a [static library](embedding.md#ios-and-swift), which `--xcframework` builds for both. A build for iOS runs on iOS 18 and later, which runs on the iPhone XS and XR and every iPhone since, and the runtime there leaves out what iOS doesn't let an app do, such as starting programs. The target is part of every key in the [object cache](#fast-builds), with the SDK's path for iOS, so builds for two targets, or against two Xcodes, never share a compiled file, and `--verbose` shows the `--target` and `-isysroot` clang gets.

### Target-specific functions

Put `@target("wasm32")` or `@target("native")` on a top-level function, including an individual `extern "C" fn`. `native` means every build target except WebAssembly, including iOS. Without `@target`, a function is present on both. Calx parses and formats both versions but only expands attributes, checks and links the selected one. Imports stay unconditional.

For example, a native build can supply the function that WebAssembly imports from its host:

```calx
@target("wasm32")
@import_module("sdk", "add")
extern "C" fn host_add(x: i32) -> i32

@target("native")
fn host_add(x: i32) -> i32 {
    return x + 2
}

@target("wasm32")
fn main() {
    println("{unsafe { host_add(40) }}")
}

@target("native")
fn main() {
    println("{host_add(40)}")    // out: 42
}
```

The WebAssembly call still needs `unsafe`. For a safe native `--plugin`, put the `unsafe` call in a WebAssembly-only function and call the native implementation directly from its native counterpart.

An imported library attribute named or aliased `target` takes precedence over `@target`. An ordinary function imported as `target` does not. Calx selects attribute functions for the program's target but runs them on the machine compiling it.

### 32-bit Arm Linux (`armv7-linux`)

`calx build --target armv7-linux` builds a program for Linux on ARMv7-A processors with NEON, as most phones and boards from 2011 to 2015 have (CLX-936). The program is linked statically with [musl](https://musl.libc.org), so it runs whatever C library the system has, and on kernels as old as Linux 3.0, which glibc no longer does.

It takes a folder with musl, compiler-rt and libcurl for the target, which `CALX_SYSROOT` names. [tools/sysroot/armv7.calx](https://github.com/ellipog/calx/blob/main/tools/sysroot/armv7.calx) makes one, on any system, from Alpine Linux's packages and curl's source:

```sh
calx run tools/sysroot/armv7.calx -- armv7
CALX_SYSROOT=armv7 calx build --release --target armv7-linux server.calx
```

`usize` and pointers are 32 bits, and a program has 3 GiB of addresses at most. The standard library works as on other Linux systems, apart from what a static program can't do:

- It opens no libraries, so `Library` and std.c's `CLibrary` fail, and `--lib`, `--staticlib`, `--cdylib` and `--plugin` are errors.
- std.http's client and std.net's TLS client use the libcurl in `CALX_SYSROOT`, linked into the program. It has no HTTP/2, and trusts the certificates in `/etc/ssl/certs/ca-certificates.crt`, so without that file every `https://` request fails with `Tls` unless it has its own `trust`. Built with a folder that has no libcurl, a program has no HTTP client.
- A [look at a thread](../std/stacks.md) that's inside one of musl's functions may show only that function.

### WebAssembly (`wasm32`)

`calx build --target wasm32` compiles C with `clang --target=wasm32-unknown-unknown -ffreestanding` and links with `wasm-ld` (`--no-entry`, `--gc-sections`, `--stack-first`) into a standalone `.wasm` module. Leave out `--lib` and `--staticlib`: the `.wasm` file is the module itself.

- **Entry points and exports.** A `wasm32` build needs `fn main()`, at least one function marked `@export_c`, or both. Each `@export_c("name")` function is exported under that name, and `fn main()` is exported as `main() -> i32`. Linear memory is exported as `memory`.
- **Host imports from the same source.** `@import_module("calcite_v1")` on an `extern "C"` block or function sets the WebAssembly import module; on an individual function, a second string sets the import symbol name (`@import_module("calcite_v1", "log")`). An `extern "C"` function without `@import_module` imports from `"env"` under its own name. On native targets `@import_module` is ignored, so the same plugin source compiles to both native C-ABI (`--staticlib`) and `wasm32`.
- **Runtime and standard library.** `usize` and pointers are 32 bits. A freestanding linear-memory runtime (`memory.grow` with segregated free lists) supports strings, formatting, `Arena`, `List`, `Deque`, `PriorityQueue`, `Map`, `SortedMap`, `LinkedMap`, `SlotMap`, `JavaHashMap`, `OpenHashMap`, `std.nbt`, `std.json`, `std.toml`, `std.math`, `std.java.math`, `std.hash`, `std.bytes`, `std.random`, `std.regex`, `std.zlib`, `std.lz4` and `std.env` (`os()` is `"wasm"`, `arch()` is `"wasm32"`). `parallel for` runs sequentially.
- **Unsupported modules.** `std.fs`, `std.net`, `std.process`, `std.thread`, `std.http`, `std.signal`, `std.keyring`, `std.c`, `std.sqlite`, `std.nbt.region`, `std.term`, `std.log`, `std.crypto`, `std.opus`, `std.panic`, `std.model`, `std.plugin`, `std.sync`, `std.ring`, `std.buffers`, `std.stage`, `std.workers`, `std.probe` and built-in OS types (`Thread`, `Library`, `Sender`, `Receiver`) are rejected at compile time when targeting `wasm32`, including transitive calls such as `std.nbt.NbtFile.open`, `std.hash.file_digest` or `std.io.Lines.next`. `std.zstd`, `std.xz`, `std.bz2` and `std.image.jpeg` work there as natively, on the one thread there is, and only a module that uses one has its code.
- **Panics and optional host hooks.** Panics trap with WebAssembly `unreachable`. If the module declares `extern "C" fn calx_panic(msg: *const u8, msg_len: usize, loc: *const u8, loc_len: usize)` (with or without `@import_module`), the runtime calls it with the UTF-8 message and source location immediately before trapping. Optional `calx_write(stream: u32, ptr: *const u8, len: usize)` receives `print`/`eprint` output, and optional `calx_random(ptr: *u8, len: usize)` backs `std.random.Random.system()`. Modules that declare none of them carry zero extra imports.

## Windows programs

On Windows, every program and library calx builds is laid out as Visual Studio's are, so Windows and its antivirus treat it as they treat theirs ([CLX-414](https://acta.aaenz.no/aaen-studios/clx#CLX-414)):

- **A version resource**, which Explorer shows in the file's Properties, under Details: the package's name as its product, its version, and the `description`, `company` and `copyright` its [calx.toml](../guide/packages.md#calxtoml) gives, or its name for the first two. A program with no calx.toml is named for its file, at version 0.0.0. Its original file name is its name with `.exe` or `.dll`, whatever `-o` calls the copy.
- **A manifest.** A program's says it runs with the rights of whoever starts it, so Windows never guesses it's an installer and asks to elevate it, as it can for one whose name holds `setup`, `install` or `update`, and that it's made for Windows 10 and 11, so it gets their behavior rather than Windows 8's. A library's says only that it's one.
- **The usual protections**: ASLR with high entropy, DEP, and no section both writable and executable, as `/DYNAMICBASE`, `/HIGHENTROPYVA` and `/NXCOMPAT` give Visual Studio's, for the console of Windows 6.0 and later.
- **Debug info in the PDB alone.** With the toolchain a release carries, mingw-w64's start-up code and libraries hold DWARF, which lld kept in each program, in sections named like `/4`, with a symbol table for their names. No program of Visual Studio's has either, and [stack traces](printing.md#panics) read the PDB, so they're left out. Hello went from 80 KB to 34 KB in a debug build, and from 84 KB to 38 KB in a release one.

The resources are a `.res` file calx writes itself, the same bytes llvm-rc would, which the object cache keeps and lld links as it does an object. Nothing in it is a time, so a program built again from the same code has the same resources, and the code and data in a program are the same bytes as before they were added: in a 4 MB server, the `.text`, `.rdata`, `.data`, `.pdata`, `.tls` and `.reloc` sections are the same in debug and release.

### Microsoft Defender

Without them, Microsoft Defender's machine-learning models took some programs calx built for malware, as `Trojan:Win32/Bearfoos.A!ml` or `Trojan:Win32/Commando.C!ml`, and quarantined them from the cache, so `calx run` said only that it couldn't run them. Programs that Rust and Go build get the same false positives, which a version resource and a manifest make rarer, but the models are Microsoft's, so nothing rules them out. When an antivirus stops a program, or takes it from the cache, `calx run` says so, and [`calx doctor`](#checking-the-toolchain) lists what Defender took from the cache in the last 30 days, with what to do:

- Change the program and build it again. It's new to Defender then, and usually runs. The same code builds to the same bytes, which it would take again.
- Report the program at [microsoft.com/wdsi/filesubmission](https://www.microsoft.com/wdsi/filesubmission) as "Incorrectly detected as malware/malicious", so the models learn.
- Turning Defender off, or leaving the cache out of its scans, isn't needed, and makes the PC less safe.

### Signing

A program signed with a code-signing certificate says who made it, which Windows, Defender and SmartScreen all take into account. calx doesn't sign what it builds, since a certificate belongs to whoever owns it; sign a release once it's built, with `signtool` from the Windows SDK:

```
calx build --release app.calx -o app.exe
signtool sign /fd sha256 /td sha256 /tr http://timestamp.digicert.com /f cert.pfx /p PASSWORD app.exe
```

A `calx build -o app.exe` after that writes the program over the signed one, since they differ, so sign after the last build. Calx's own releases are signed this way when CI has a certificate: [tools/release/package.calx](../../tools/release/package.calx) signs `calx` and `calx-update` before it packages them when `CALX_SIGN_CERT` names a `.pfx`, with its password in `CALX_SIGN_PASSWORD`, which CI sets from the repository's `WINDOWS_SIGNING_CERT` and `WINDOWS_SIGNING_PASSWORD` secrets. Without them, nothing is signed.

### Windows Firewall

On Windows, `calx run`, `calx file.calx`, `calx test` and `calx serve` don't start the program from its place in the cache, whose name is a hash of what it holds and so changes with each edit. Each script's program starts from a path of its own, `run\HASH\NAME.exe` in the cache, where `HASH` is a hash of the script's full path, whether it's a test build, and the build mode, and `NAME` is the script's name, or its folder's and its own for a `main.calx`, as `app-main.exe`. Windows Defender Firewall keeps its answer for each program's path, so a script that listens on every address, such as a server given `--bind ""` or one that uses [std.net.mdns](../std/net-mdns.md), is asked about once, as `python server.py` is, and not again each time it's built anew. `--verbose` says which path a program starts from.

- The program there is a hard link to the one in the cache, which takes no room, no time, and no new scan from Defender, or a copy of it where the cache's file system has no hard links. With nothing changed, finding it there takes two files opened and nothing written.
- It's the one file under the cache that's replaced, when the script's program has changed. A program still running from there, such as a server started before the edit, is renamed aside, since Windows can't replace a program that's running, and it runs on as it was; what was renamed aside goes the next time the program changes after it has ended. From the moment calx finds the program there until it has started, the file is held, so a run beside it can't put another program there in between. Where it can't be put there, such as while another run holds it, the program starts from its place in the cache, as before.
- The cache keeps the folders of the 256 scripts that ran most recently, but for any that ran in the last 10 minutes, and deletes the rest. A script whose folder went, or one moved to another folder or another worktree, is a program the firewall asks about once more.
- On Linux and macOS the program starts from its place in the cache, as before.

## Fast builds

Building should take moments, so the command avoids every step it can:

- **Nothing changed, nothing done.** Each `check`, `build`, `run` and `test` keeps a record in the cache of every file it read, with its size and modified time: the program's modules, the files it embeds, `calx.toml` and `calx.lock`, the runtime's files and clang. It also records each folder an import looked through (falling back to a directory listing hash when a folder's timestamp changes from an atomic editor save) and the content-addressed outputs of library attributes such as `@cli` and `@wire`. A later command that finds them all as they were, with the same compiler, options, folder and environment, skips reading, checking and emitting altogether — cutting a repeat `calx check` on Calcite (703,332 lines, 454 modules) to 2.2 ms and a no-op debug or release `calx build` to 2.5–2.8 ms. A file changed in the two seconds before a build isn't recorded until it's older, since it could have changed as it was read, and some file systems keep times only to two seconds. `--timings` says when a build was skipped.
- **Incremental stub frontend and parallel checking.** On a cold check or build, module loading, parsing, type-checking, generic instantiation waves, move checking and C emission run in parallel across cores. After a build, the compiler writes a compact binary manifest and a stripped stub pack of module signatures. On a later edit, clean modules load only their stubs and reuse their cached `.o` files directly, so only the edited module (and transitive dependents if a public signature or layout changed) is checked and emitted. Modules over 64 KB use intra-file sharding, tracking per-function body hashes and references so a one-line body edit checks, emits and compiles only the touched shard. The C and libraries a package's calx.toml lists carry over to such a build. A program whose packages use `pkg_config` is built in full each time, since what `pkg-config` answers can change without a file the build reads changing.
- **Sharding, grouping and shared units.** Large modules are split deterministically into multiple C shards so clang compiles them in parallel. A debug build splits by name, and a release build keeps functions beside the ones they call, `static` where no other shard calls them, since clang puts little inline from another file. In the same way, small modules on large projects are grouped to avoid hundreds of short clang spawns, shared generic instantiations, nontrivial glue and map/set table helpers live in shared units instead of being duplicated across every module, and large constant `List` literals emit `static const` backing arrays with `memcpy`. A unit defines a struct only when its code uses the struct's layout. When code only passes a pointer to it on, the unit just declares it. In large projects, grouped modules and shared generics that use the same large struct (64 fields or more) go in the same units, and shared generics then go by the module they're written in. So adding a field, or editing one module, recompiles few of these units. Embedded files (`embed`) are grouped per module and skipped by the front end.
- **The runtime's parts are found in one pass.** Parts of the runtime that only some programs call, such as networking, zlib or the text methods, are linked only into those, and which they are comes from scanning the emitted C in parallel.
- **The object cache.** clang's output is cached under a hash of the C text, the flags and the clang executable. When a file's C is unchanged, clang doesn't run for it. The same program always gives the same C: nothing in it follows where the compiler's data was in memory, which differs from run to run on Windows. Extern prototypes omit parameter names so reverting an edit produces identical C and reuses cached `.o` files.
- **The runtime is compiled once** per build mode and clang version, then reused from the cache. When the program's C is what a build before made, the program that build linked is reused from the cache (using `FICLONE` reflinks on Linux).
- **Little work around the front end.** The cache keys are hashed eight bytes a step, and the runtime's headers once for all of them rather than again for each file. Files are read with the system's own calls, straight into memory at their size, and clang jobs are scheduled largest-first (`pidfd_open` + `poll` on Linux). Cache trimming is throttled to at most once every 30 seconds.
- **Selective ThinLTO release links.** Programs link with lld when it's installed next to clang or on `PATH`. In release builds, hot units and the core runtime compile with `-flto=thin`, while large units, shared glue, embeds and cold optional runtime files compile as native machine code. lld keeps ThinLTO machine code in its own cache and runs post-link optimization across every logical processor, keeping a cold ThinLTO link of Calcite under 0.5 s and a one-line edit link under 75 ms.
- **The linker runs directly.** clang's driver only works out the linker's command line, and starting clang costs about 18 ms. So the first link asks clang for that command once, and caches it. If a cached command fails, say after a Visual Studio update, clang works it out again.
- **A link is done when lld says so.** On Windows a program isn't counted as ended until the system has closed every file it held. lld holds each file of machine code it adds to its cache open until it exits, and Windows Defender scans each one as it's closed, one after another. Waiting for that kept a release build of 64 modules from an empty cache waiting 0.38 s after lld had finished, so the build goes on once lld has exited, and lets the system close its files behind it.
- **Batched test workers.** On POSIX systems, `calx test` runs tests through persistent worker processes (`memfd_create` + `posix_spawn`) instead of spawning a new process per test, recycling a worker automatically after a panic, crash or process-mutating call. Large test files shard across four C units so they compile in parallel.

Measured on the reference machine (Intel Core i9-13900K, Linux, commit `2477f71`) on a snapshot of [Calcite](https://github.com/ellipog/calcite) (703,332 lines, 454 modules), `calx test` on 200 tests, and `tests/run.calx --help`:

| | Cold | 1-line edit | Unchanged |
| --- | --- | --- | --- |
| `calx check`, Calcite | 611 ms | 100 ms (`132 ms` in `server/network.calx`) | 2.2 ms |
| `calx build` (debug), Calcite | 3.19 s | 255 ms (`459 ms` in `server/network.calx`) | 2.8 ms |
| `calx build --release` (ThinLTO), Calcite | 13.1 s | 341 ms (`1.19 s` in `server/network.calx`) | 2.5 ms |
| Release ThinLTO link, Calcite | 477 ms | 66 ms (`74 ms` in `server/network.calx`) | — |
| `calx test`, 200 tests | 52 ms | — | 3.1 ms |
| `tests/run.calx --help` (`@cli`) | 291 ms | — | 2.2 ms |

Earlier small-program debug numbers on the same machine:

| | Windows 11 | Linux (WSL 2) |
| --- | --- | --- |
| `calx run` with nothing changed | 13 ms | 13 ms |
| `calx check` | 6 ms | 10 ms |
| `calx run` after an edit | 110 ms, of which 70 ms is Windows Defender | 40 ms |
| `calx run` with a cold cache, compiling the runtime too | 250 ms | 125 ms |

Windows Defender scans every new executable the first time it starts, which costs about 70 ms and comes after the build. An exclusion for the cache folder removes that, at the cost of Defender no longer scanning what's built there.

## Packages

`check`, `build`, `run`, `test`, `analyze`, `emit-c` and `expand` look for the `calx.toml` nearest the main file, in its folder and then each folder above it, and load the [packages](../guide/packages.md) it lists, as Cargo finds `Cargo.toml`. With none, a program is its own modules, as it always was. `calx eval` and `calx serve` use no packages.

- **Path dependencies** are read where they are, so an edit to one is in the next build, as `pip install -e` does.
- **Git dependencies** are fetched with `git`, which has to be on `PATH` for that. Each repository is cloned once into the cache, at `git/NAME-HASH/db`, a bare clone, and each commit a build uses is checked out beside it, at `git/NAME-HASH/checkouts/COMMIT`, with its files exactly as they were committed, whatever git's line-end settings are. While it fetches, calx says `Fetching NAME from URL` on standard error. calx turns off git's prompts for a name and a password, which would wait for an answer nobody sees, so a private repository is reached as git reaches one without asking: by SSH keys or a credential helper.
- **calx.lock**, beside the main package's calx.toml, pins each git dependency to a commit. calx writes it when a dependency isn't pinned yet, or its tag, branch or rev changed, and leaves it as it is otherwise, `\r\n` line ends too. A build of pinned commits that are in the cache runs no git, so it works offline, and so does one of a tag the cached clone already has. A branch, or a repository's default branch, is fetched to find its newest commit, so pinning one for the first time needs the network.
- **C and C++**: the files a package's calx.toml lists under [`[c]`](../guide/packages.md#c-and-c-in-a-package) are compiled with the build's clang and linked into the program, with the libraries it names, each object cached as the program's own C is (CLX-371).
- A build's [record](#fast-builds) includes each calx.toml and calx.lock it read, and each folder it looked for a calx.toml in, so adding one above a program, or changing one, means a full build.

`calx clean` removes the fetched repositories with the rest of the cache. The next build fetches the commits calx.lock pins again, which needs the network.

## Environment

| Variable | Meaning |
| --- | --- |
| `CALX_CC` | The clang to use. Otherwise the one the installation carries in `toolchain/bin`, or else `clang` on `PATH` |
| `CALX_HOME` | Where the runtime and the [standard library](modules.md#the-standard-library) are. Otherwise, the installation `calx` is in: the folder above its `bin`, which holds `runtime` and `std`. A compiler built from source that isn't in one uses the checkout it was built from |
| `CALX_CACHE` | The object cache, which holds the git [packages](#packages) fetched too. Otherwise `%LOCALAPPDATA%\calx\cache` on Windows, `$XDG_CACHE_HOME/calx`, or else `~/.cache/calx` on Linux and `~/Library/Caches/calx` on macOS. On Windows it can be at any length: past 100 characters, calx names what's under it in the `\\?\` form, which Windows, clang and lld take past the usual 260 |
| `CALX_SYSROOT` | The folder with musl, compiler-rt and libcurl that builds for [`armv7-linux`](#32-bit-arm-linux-armv7-linux) use. Otherwise `toolchain/armv7-linux-musleabihf` in the installation |
| `CALX_RUNNER` | A program that `calx run` starts another target's program with, given its path and then its arguments, such as QEMU's `qemu-arm`. Without it, `calx run` with another target is an error |
| `CALX_CACHE_MB` | How many megabytes the cache keeps of compiled files, and of programs, however many files that is. Otherwise the limits below hold. For a CI job that builds more than they hold and keeps the cache for its next run. `calx clean --keep-mb N` trims it the same way without a build |
| `CALX_CPU` | The [processor level](#processor-levels) a release build counts on when `--cpu` doesn't say, such as `x86-64-v2`. Otherwise x86-64-v3 on x86, the M1's on macOS and the iOS simulator, the A12's on iOS, and ARMv8.2 on Arm Linux and Windows |
| `CALX_LEAKS` | Set to `1`, a program built in debug keeps where each block of memory was allocated, so if it ends with blocks still allocated, it says where each came from ([build modes](#build-modes)). The program reads it, not `calx` |
| `CALX_TRACE_DEBUG` | Set to `1`, a program on Windows writes what dbghelp says of each frame of a stack trace to standard error: its address, its name and line or the error, and the PDB it came from. For bringing traces up on a new system. The program reads it, not `calx` |
| `CALX_LTO` | Set to `0`, release builds leave out ThinLTO and optimize each file alone, as they do without lld. Each file's machine code is then kept in the object cache, so a build that finds all its files there only links, where ThinLTO makes the machine code again in every link. That suits a test run that builds many programs and keeps its cache. Their code can be slower, since a call to another module no longer inlines. Set to `all`, ThinLTO also takes the files of over 2 MB of C, which are otherwise compiled alone to keep links short ([Fast builds](#fast-builds)). It's for a build you ship: the largest modules of a program can be its hottest, but every link then optimizes them again. Set to `2` (or `full`), release builds use whole-program Full LTO (`-flto=full`) across all modules and runtime units instead of ThinLTO; `1` selects ThinLTO |
| `CALX_JOBS` | How many processors calx uses at most, a number from 1 up, when [`--jobs`](#options) doesn't say: its own threads, the clangs a build runs at once, lld's threads, and ThinLTO jobs unless `CALX_LTO_JOBS` is set. Otherwise one for each logical processor this process may use. Fewer take less memory, for a machine doing other things, and longer. The program is the same either way |
| `CALX_LTO_JOBS` | How many ThinLTO jobs a release link runs, a number from 1 up. Otherwise as many as `--jobs` or `CALX_JOBS` says, or else one for each logical processor, as the build runs clang. The program is the same either way, so changing it links nothing again |
| `CALX_PGO` | Set to `generate`, a release build counts how often each branch is taken as it runs (`-fprofile-generate`). Set to the path of a `.profdata` file, it's optimized with those counts (`-fprofile-use`), and says so if they're out of date ([building with a profile](#building-with-a-profile)). The same source and profile make the same program each time |
| `CALX_ALLOC_LOW_MEM` | Set to `1`, the program's allocator trims large-block caches (16 MiB cap, 10 ms purge delay) and lowers per-thread small-block retention to trade throughput for lower resident memory. The program reads it, not `calx` |
| `CALX_HUGEPAGES` | Set to `1`, the program's allocator requests huge pages: on Linux for small blocks and for allocations of 2 MiB and up (`MADV_HUGEPAGE`), on Windows for allocations over 64 MiB (`MEM_LARGE_PAGES`), falling back silently when unavailable. A program that uses a lot of memory can be faster with it, and takes a little more. The program reads it, not `calx` |
| `CALX_NO_UPDATE_CHECK` | Set to anything, turns off the [daily check](#updating) for a newer release |
| `CALX_PROFILE` | Set to `1`, builds keep every function's frame pointer, so a sampling profiler such as `perf record -g` sees the calls that led to each sample. It costs a register, a few percent of speed, so it's off otherwise |
| `CALX_RELEASES` | Where `calx update` finds releases. Otherwise `https://github.com/ellipog/calx/releases`. For a mirror, or a test |

`calx run` sets two for the program it runs. `CALX` is the path of the `calx` that runs it, as Python's `sys.executable` is, so a script that builds or checks other programs, such as [the test suite](../../tests/run.calx), uses the same compiler, and so do the programs it starts. `CALX_SCRIPT` is the full path of the file, which [`std.env.script()`](../std/env.md) gives; the program's runtime takes it out of the environment as it starts, so a program it starts doesn't see it.

The cache keeps the 64 programs and 1024 compiled files used most recently, and at most 256 MB of each, or as many megabytes of each as `CALX_CACHE_MB` says, and deletes the rest after each build. It keeps the code attributes generated for the 256 programs that used it most recently, and the [records](#fast-builds) of the last 1024 builds. Anything used in the last 10 minutes stays, past those limits, since a build running beside this one may need it. lld keeps at most 512 MB of release builds' machine code in its `lto` folder. Deleting the cache is always safe.

Builds can share a cache at the same time, as a test suite's do. Each writes a file under a name of its own and then puts it in the cache whole, so no build sees half a file. A file in the cache is never replaced: when two builds make the same object, library or program at once, the first to finish keeps its file there and the other throws its own away. So a build that's archiving or copying a file never finds a different one there partway through (CLX-419).

`calx build` copies what it built out of the cache. On Windows, the program's line tables are in a PDB, which goes beside it with the same name, as `hello.pdb`, so stack traces and debuggers still find them after the cache lets the program go. On Linux they're in the executable itself. A file that already holds what it would get isn't written again, only given the time now. So a build that changed nothing writes nothing, a program that's running doesn't stop it, and Windows doesn't scan the program again, which took 20 ms of each build. A cached `calx build` of a small program that uses std.regex took 84 ms before these changes and takes 46 ms. The two are compared file to file, a block at a time, rather than read into memory whole, so a cached build of a program that embeds 16 MB takes 17 ms, against 10 ms for hello; reading them whole took it 40 ms.

## Checking the toolchain

`calx doctor` checks what building programs needs, and for each problem says how to fix it:

```
calx doctor

  ok    calx 0.2.0 (3f9c2a1b7d4e, 2026-11-01) at C:\Users\you\.calx\bin\calx.exe
  ok    builds for x86_64-windows (Windows, x64), release builds for x86-64-v3
  ok    runtime and standard library in C:\Users\you\.calx
  ok    clang 23.1.5 at C:\Users\you\.calx\toolchain\bin\clang.exe (the one Calx carries), building for mingw-w64 and the UCRT
  ok    lld, which links faster and optimizes across modules in release builds
  ok    builds and runs a program in a debug build (176 ms)
  ok    builds and runs a program in a release build (190 ms)
  ok    calx on PATH is this one
  ok    build cache in C:\Users\you\AppData\Local\calx\cache, 412 MB
  ok    Microsoft Defender: nothing in the build cache taken in the last 30 days
  ok    updates: `calx update` installs new releases, and a daily check says when there's one

Everything works.
```

The target is the system and processor it builds programs for, which is the one it runs on, and the processor a release build counts on: x86-64-v3, with AVX2, on x86; the M1's, which every Apple Silicon Mac has, on macOS; and ARMv8.2 on Arm Linux and Windows. With `CALX_CPU` set, it says that level, and fails if it isn't one the target has. On a Mac with Xcode, it says it builds for iOS too, and names the SDKs; without Xcode it says nothing of iOS, since nothing's wrong. It finds clang as a build does: `CALX_CC`, then the toolchain the installation carries, then `PATH`, and says if the toolchain the release builds with isn't the one installed, which `calx update --toolchain` mends. The real test is building a program, in debug and release, which is what everything else is for. When that fails, it shows what clang said and names what's missing: on Windows, mingw-w64's headers and libraries beside the toolchain's clang, or with another clang, the C runtime and SDK from Visual Studio's Build Tools; on Linux, the C library's headers. On Windows, it asks Microsoft Defender, with its own `Get-MpThreatDetection`, which needs no administrator, what it found in the last 30 days, and warns of any program it took from the build cache, by name, with what to do ([Microsoft Defender](#microsoft-defender)); where another antivirus has taken Defender's place, it says nothing. It exits with 1 if something needs fixing, and 0 if not. A failed build points at it too.

## Updating

An installed Calx updates itself from the releases on [GitHub](https://github.com/ellipog/calx/releases):

```sh
calx update                # install the newest release on this one's channel
calx update --check        # say whether there's a newer one, and change nothing
calx update --nightly      # follow the nightly releases from now on
calx update --stable       # follow the stable releases from now on
calx update --to 0.2.0     # install a version, newer or older
calx update --rollback     # put back what the last update replaced; again, to undo that
calx update --toolchain    # install the toolchain this release builds with, if it isn't there
```

- **Channels.** Stable releases are tagged `vX.Y.Z`. A nightly is published for every push to `main` that passes CI, with a version such as `0.2.0-nightly.202611011530`, a prerelease of the next stable version. `calx update` stays on the channel of the version that's running. Until there's a first stable release, the stable channel follows the nightlies.
- **Every version stays installable.** Each nightly is a release of its own too, tagged `v` and its version, such as `v0.2.0-nightly.202611011530`, which is never deleted, so `--to` installs any nightly however old, and a project can pin one: the install scripts take it in `CALX_VERSION` ([Pinning a version](../guide/install.md#pinning-a-version)). The `nightly` release holds the newest two and names the newest in its `version.txt`, which is what `--nightly` follows. For a nightly from before nightlies had releases of their own, `--to` looks in `nightly`. With `CALX_RELEASES` set, the releases come from a mirror laid out the same way.
- **Each download is checked** against the SHA-256 the release publishes beside it, and nothing changes if it doesn't match. Releases come only from github.com/ellipog/calx, over HTTPS, so the trust is in that account and TLS. They aren't signed.
- **The swap is quick and can't leave half an installation.** The new release is unpacked beside the installation, then each part is renamed into place, with what it replaces renamed into `.update/old`. If a rename fails, the ones before it are put back. On Windows, the running `calx.exe` is renamed out of the way, which Windows allows, where overwriting it isn't.
- **The toolchain is its own download.** clang, lld and what they build with are most of a release, 60 MB on Windows and 90 MB on Linux, and change only with LLVM. So a release's archive names the toolchain it builds with in `toolchain.txt`, an archive of its own in the same release, and an update downloads it only when `toolchain/VERSION` isn't that one, which keeps most updates to 6 MB. A new toolchain is checked and unpacked before anything moves, and the one it replaces goes into `.update/old` with the rest, so `--rollback` brings it back too. `--toolchain` installs the one the release names if it's missing, which the install scripts run.
- **A build from source** says to update with `git pull` and a rebuild, and how to install a release instead.

`calx update` runs `calx-update`, a Calx program that ships beside `calx` in each release: [tools/update/update.calx](../../tools/update/update.calx). It's built on [`std.http`](../std/http.md), [`std.hash`](../std/hash.md), [`std.zip`](../std/zip.md) and [`std.tar`](../std/tar.md).

### Cleaning, uninstalling and completions

```sh
calx clean                 # remove the build cache, and say how much that freed
calx clean --keep-mb 1100  # keep 1100 MB of compiled files and 1100 MB of programs, used most recently
calx uninstall             # remove Calx, after asking
calx uninstall --yes       # the same, without asking, for a script
calx completions bash      # print the completions for a shell
```

- **`calx clean`** removes the [cache](#fast-builds): every compiled object and program, what attributes answered, the git [packages](#packages) fetched, and what the daily check found. The next build makes what it needs again, so it's always safe, though a build running at the same time may fail and need running again. On Windows a program that's running holds its file, which is kept, and `calx clean` says how many were.
- **`calx clean --keep-mb N`** trims the cache instead, as a build does with `CALX_CACHE_MB`: it keeps the compiled files and the programs used most recently, up to N megabytes of each, deletes the rest, and says how much it freed and how much is left. As after a build, what was used in the last 10 minutes stays past the limit, and so does the newest of each. A CI job that keeps its cache between runs can run it before saving the cache, to save what its builds used without the leftovers of older runs. The rest of the cache, the packages fetched among it, stays.
- **`calx uninstall`** removes what the install script made: the installation folder, its build cache, and its `bin` from your PATH. On Windows that's your user Path in the registry, and on Linux the `# Calx` lines the script added to `~/.profile`, `~/.bashrc` and `~/.zshrc`. It says what it will remove and asks first, unless given `--yes`; without a terminal to ask in, it needs `--yes`. `CALX_NO_MODIFY_PATH=1` leaves PATH alone, as it does for the install script. On Windows the folder is removed just after the command ends, since a running `calx.exe` can't remove itself. If something still holds a file in it, such as a virus scanner, it tries again each second for 30 seconds. A Calx built from source has nothing to uninstall, and says so.
- **`calx completions SHELL`** prints a completion script for `bash`, `zsh`, `fish` or `powershell`: the commands with what each does, their options, and `.calx` files. The script's first line says where it goes:

| Shell | Add |
| --- | --- |
| bash | `eval "$(calx completions bash)"` to `~/.bashrc` |
| zsh | `eval "$(calx completions zsh)"` to `~/.zshrc`, after `compinit` |
| fish | `calx completions fish > ~/.config/fish/completions/calx.fish`, once |
| PowerShell | `calx completions powershell \| Out-String \| Invoke-Expression` to `$PROFILE` |

### The daily check

At most once a day, a command starts `calx-update` in the background to look for a newer release, and goes on without waiting. Each command reads what the last check found from one small file in the cache. When a newer release is out, a command says so on standard error, at most once a day:

```
calx 0.2.0 is out; you have 0.1.0. `calx update` installs it.
```

Nothing is checked or said when standard error isn't a terminal, with `--json`, in CI (when `CI` is set), with `CALX_NO_UPDATE_CHECK` set, or in a build from source. A failed check, such as one offline, says nothing, and waits a day like any other.

## Errors

Errors are printed in source order, in the form `path:line:column: error: message`, followed by the line and a caret under the problem, the way clang prints them. A note can follow, pointing at a related place. There are no warnings: everything the compiler objects to is an error (D63).

In a terminal, the line has its number in a grey gutter beside it, `error:` and the caret are red, and the names in the message are amber ([in a terminal](#in-a-terminal)):

```text
broken.calx:2:22: error: expected `i32`, found `str`
  2 │     let total: i32 = "12"
    │                      ^~~~
```

## Errors for editors

`--json` prints the errors on standard output instead, one JSON object per line, for editors and other tools. `--stdin` reads the file's text from standard input, so an editor can check text it hasn't saved. The path on the command line still names the file in errors, and its folder is where imports will be found.

```sh
calx check --json --stdin src/main.calx < unsaved-text
```

```json
{"severity":"error","file":"src/main.calx","range":{"start":{"line":2,"character":14},"end":{"line":2,"character":15}},"message":"unknown name `x`","notes":[]}
```

| Field | Meaning |
| --- | --- |
| `severity` | `error`, or `warning` for a deprecation |
| `file` | The path as the compiler was given it, or `null` for an error that isn't about a place in a file |
| `range` | Where the problem is. Lines and characters count from 0, and characters are UTF-16 code units, as editors and the Language Server Protocol count them. An empty span becomes the one character it's at, so there's always something to underline |
| `message` | The message, as the text form prints it |
| `notes` | Related places, each with its own `file`, `range` and `message` |

The status is 1 when there are errors, as without `--json`. The test suite checks that every error test reports the same errors at the same places in both forms. An editor that speaks the Language Server Protocol gets more from [`calx lsp`](editors.md#the-language-server), which stays running and answers over its standard input and output.
