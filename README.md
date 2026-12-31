<picture>
  <source media="(prefers-color-scheme: dark)" srcset="assets/logo/calx-banner-dark.png">
  <img src="assets/logo/calx-banner.png" alt="Calx" width="100%">
</picture>

Calx is a general-purpose compiled language. Its compiler is written in C++ and emits C, which clang builds on Windows and Linux, on x64 and Arm64, and on macOS on Apple Silicon. The largest Calx program so far is [Calcite](https://github.com/ellipog/calcite), a Minecraft Java Edition server in development, which aims to behave exactly as the official server does.

Website and docs: **[calxlang.com](https://calxlang.com)**

What sets it apart:

- **Fast to run.** Raw compute loops match C built with the same clang flags, while Calx's custom allocator, runtime and standard library drive its leads in the [language benchmarks](#performance). On the [tick-loop benchmark](docs/benchmarks.md) (a fixed game-server simulation with the same algorithms and checksum), Calx takes about 0.7× its safe-Rust reference's time per tick, with one thread or 24, on Windows and Linux.
- **Deterministic math.** Integers and floats give the same bits on every platform. The rules match Java's, so code ported from Java gives the same results.
- **Memory-safe by default.** Ownership is checked at compile time and costs nothing at run time: no garbage collector, no reference counts. Unchecked code is opt-in, inside `unsafe`.
- **Deterministic parallelism.** `parallel for` runs a loop's iterations across every core, and the compiler checks that no iteration touches what another one changes. A program prints the same output with one thread or many, and `std.mail` delivers messages between actors in a fixed order at each barrier.
- **Strict by default.** No implicit conversions, no dropped values, no unused names and no shadowing. Each mistake gets an error that says what to write instead.
- **Fast to build.** On [Calcite](https://github.com/ellipog/calcite) (703,000 lines, 454 modules), `calx check` takes 0.61 s cold, 100 ms after a one-line edit and 2.2 ms unchanged; a debug rebuild takes 255 ms, a release ThinLTO rebuild 341 ms (66 ms link), and `calx test` runs 200 tests in 52 ms cold and 3.1 ms warm.

Status: Calcite's Phases 0 to 6 have passed their gates (the compiler's core, the protocol, chunks, storage, regions, world generation and simulation), with Phase 7 (the plugin host) and Phase 8 (benchmarks and own servers) next. The compiler builds integers, floats, arrays, structs, enums, tuples, optionals, type aliases, `match`, generics, interfaces, modules, `String`, `List`, `Map` and `Set`, error values (`T ! E`, `fail`, `try`), closures, `unsafe` code with C functions, `parallel for`, libraries a program opens while it runs, for plugins, and attributes that libraries define in Calx, which generate code while the program compiles. They give Java's results on every platform. The standard library has:

- **Files, processes and the terminal:** `std.fs`, `std.path`, `std.process`, `std.signal`, `std.env`, `std.io`, `std.term`, `std.cli`, `std.shell` and `std.log`.
- **Text and data:** `std.json`, `std.yaml`, `std.toml`, `std.ini`, `std.csv`, `std.xml`, `std.html`, `std.sqlite`, `std.regex`, `std.textwrap`, `std.diff`, `std.unicode`, `std.url` and `std.uuid`.
- **Compression and archives:** `std.zlib`, `std.zstd`, `std.xz`, `std.lz4`, `std.zip` and `std.tar`.
- **Numbers:** `std.math`, `std.bigint`, `std.decimal`, `std.stats`, `std.random` and `std.java.math`.
- **Networking and threads:** `std.net` (TCP and UDP driven by events on IOCP, epoll and kqueue, with multicast), `std.net.tls` (a client's side of TLS for any protocol), `std.net.mdns` (mDNS and DNS-SD, as zeroconf does), `std.http`, `std.http.server`, `std.http.websocket` and `std.http.sse`, `std.mail` (messages between actors), `std.thread`, `std.stacks` (what each thread is doing), `std.pool`, `std.sync` (events, stop tokens and locks), `std.ring` (a lock-free queue between two threads), `std.buffers` (pools of buffers that devices use), `std.stage` (bounded queues that say what's dropped), `std.workers` (groups of threads that end together) and `std.bounded` (a list and a deque that never grow).
- **Speed:** `std.kernels` (audio, colour, movement and palettes as vector code), `std.layout` (tables of rows, columns or blocks), `std.blocks` (parallel sums and fills that don't depend on the number of threads) and `std.observe` (counters for a running program).
- **The rest:** `std.crypto`, `std.hash`, `std.keyring` (the system's credential store), `std.c` (C's type names, C strings, and C libraries opened while the program runs), `std.image` (PNG and JPEG), `std.time`, `std.meta` (declarations for attributes), `std.build`, `std.probe` (what a part of a program allocates and waits for), `std.text.utf16`, and, for Calcite, `std.palette`, `std.text.mutf8` and the Java-compatible collections and strings.

The [reference](docs/README.md#reference) lists what's built.

## Performance

On our 25 [language benchmarks](docs/language-benchmarks.md) (Benchmarks Game compute, JSON, CSV, sorting, hash maps, allocation, compression and parallel loops, measured on an i9-13900K), each language implements the same algorithm using its standard or common default libraries and must print identical output (C sits out the 6 benchmarks libc doesn't cover; Python sits out PNG and parallel loops). Counts show how many programs Calx ran faster on, within 5% (even), or slower on, with parallel loops counted on all 32 threads:

| Calx against | Programs | Windows 11 | Linux (WSL2) |
| --- | --- | --- | --- |
| C | 19 | 15 faster, 4 even | 12 faster, 7 even |
| Rust | 25 | 19 faster, 5 even, 1 slower | 17 faster, 6 even, 2 slower |
| Go | 25 | 19 faster, 3 even, 3 slower | 17 faster, 4 even, 4 slower |
| Python | 21 | 21 faster | 21 faster |

Raw compute loops (n-body, spectral-norm, mandelbrot) match C, since Calx compiles through C at the same clang flags (`-O3 -march=x86-64-v3 -flto=thin`). The wins over C, Rust and Go come from Calx's custom allocator, runtime and standard library (hash maps, sort, `std.json`, `std.csv`, `std.regex`, `std.bigint`, `std.image.png`, string views) compared against libc and default libraries (such as system `malloc`, `qsort`, per-benchmark C maps, Rust's default SipHash maps and `serde_json`).

The [language benchmarks page](docs/language-benchmarks.md) has every median, peak memory, why Calx is slower where it is, and build and startup times. [calxlang.com/performance](https://calxlang.com/performance/) draws them for either system, and all 25 programs are in [`bench/suite`](bench/suite).

On the [scripting benchmarks](docs/scripting-benchmarks.md), against Rust and Python on the same machine, each figure is the best times of a benchmark's steps added up, from 5 runs. The page has each step, and the CPU time and memory each program used:

| | Platform | Calx | Rust | Python |
| --- | --- | --- | --- | --- |
| Taking 10.4 MB of CSV apart | Windows 11 | **6.50 ms** | 17.1 ms | 112 ms |
| | Linux (WSL2) | **7.18 ms** | 17.8 ms | 80.0 ms |
| Writing 1.6 million numbers as text | Windows 11 | **18.7 ms** | 45.2 ms | 214 ms |
| | Linux (WSL2) | **20.2 ms** | 45.3 ms | 169 ms |
| 12.6 MB of JSON parsed, written and read into records | Windows 11 | **63.7 ms** | 124 ms | 434 ms |
| | Linux (WSL2) | **65.1 ms** | 72.8 ms | 268 ms |
| A tree of 10,000 files walked and globbed | Windows 11 | **30.6 ms** | 33.0 ms | 72.3 ms |
| | Linux (WSL2) | **3.59 ms** | 5.35 ms | 13.2 ms |
| The smallest program, run | Windows 11 | **7.27 ms** | 7.74 ms | 22.5 ms |
| | Linux (WSL2) | **0.31 ms** | 0.32 ms | 6.27 ms |

Build and test times on the same i9-13900K (Linux, commit `2477f71`), measured on a snapshot of [Calcite](https://github.com/ellipog/calcite) (703,332 lines, 454 modules), `calx test` on 200 tests, and the `@cli` test runner (`tests/run.calx --help`):

| | Cold | 1-line edit | Unchanged |
| --- | --- | --- | --- |
| `calx check` | 611 ms | 100 ms | 2.2 ms |
| `calx build` (debug) | 3.19 s | 255 ms | 2.8 ms |
| `calx build --release` (ThinLTO) | 13.1 s | 341 ms | 2.5 ms |
| Release ThinLTO link | 477 ms | 66 ms | - |
| `calx test` (200 tests) | 52 ms | - | 3.1 ms |
| `tests/run.calx --help` (`@cli`) | 291 ms | - | 2.2 ms |

On Calcite's largest module (`server/network.calx`), a one-line edit takes 132 ms to check, 459 ms in debug, and 1.19 s in release (74 ms ThinLTO link). With `CALX_LTO=0`, a release build takes 12.0 s cold and 337 ms after a one-line edit.

Earlier cross-platform build times on the generated 64-module program (9,900 lines), recorded before the incremental frontend, module sharding and selective ThinLTO landed in `2477f71`:

| | Windows 11 | Linux (WSL2) |
| --- | --- | --- |
| `calx check`, 64 modules (9,900 lines) | 32 ms | 24 ms |
| Debug build of those 64 modules, empty cache | 520 ms | 278 ms |
| Debug rebuild after changing one module | 123 ms | 78 ms |
| `calx run` of a small program, empty cache | 274 ms | 302 ms |
| `calx run` of it again, nothing changed | 16 ms | 21 ms |

Milliseconds per tick on the [tick-loop benchmark](docs/benchmarks.md), a fixed game-server simulation written in safe Calx and safe std-only Rust with the same algorithms and checksum, measured on an i9-13900K. Each figure is the median of 10 runs of 1,000 ticks. The Rust reference was built with rustc 1.91.1 (LLVM 21.1), and Calx with clang 23.

| Platform | Calx, 1 worker | Rust, 1 worker | Calx, 24 workers | Rust, 24 workers |
| --- | --- | --- | --- | --- |
| Windows 11 | **18.06** | 25.75 | **2.25** | 3.41 |
| Linux (WSL2) | **18.01** | 26.04 | **2.46** | 3.52 |

CI runs the tick loop and checks its checksum on every push. It also times the builds. The raw results are in [bench/results](bench/results).

## Installing

On Windows, in PowerShell:

```powershell
irm https://calxlang.com/install.ps1 | iex
```

On Linux:

```sh
curl -fsSL https://calxlang.com/install.sh | sh
```

Each brings the toolchain it builds programs with, clang and lld from LLVM 23, so there's nothing else to install. Then `calx update` keeps it up to date ([Install Calx](docs/guide/install.md)).

## Building

To build the compiler from source, you need CMake, Ninja and clang (LLVM 18 or later, with lld). [Install Calx](docs/guide/install.md#building-from-source) has the steps for each platform.

```sh
cmake -S compiler -B build/compiler -G Ninja -DCMAKE_CXX_COMPILER=clang++
ninja -C build/compiler
build/compiler/calx run tests/basics/hello.calx
```

`build/compiler/calx run tests/run.calx` runs the test suite with that compiler, and it includes every example in the docs. CI runs it in debug and release on Windows and Linux, on x64 and Arm64, and on macOS.

## Editors

The VS Code extension in [tools/vscode](tools/vscode/README.md) highlights Calx, shows the compiler's errors as you type, and runs files. Install it with `calx run tools/vscode/package.calx -- --install`. Zed, Neovim, Vim, Helix, Sublime Text, bat and JetBrains IDEs get highlighting from the folders beside it, and Zed, Neovim and Helix use the tree-sitter grammar in [tools/tree-sitter-calx](tools/tree-sitter-calx/README.md) ([editor support](docs/reference/editors.md)).

Acta board: aaen-studios/clx ([open](https://acta.aaenz.no/aaen-studios/clx)). The phase gates are on Calcite's board, aaen-studios/calcite.

## Docs

Read them on [calxlang.com/docs](https://calxlang.com/docs/), or here, starting at [docs/README.md](docs/README.md). To learn the language, follow the [guide](docs/guide/getting-started.md), which builds a small program step by step. The docs are written alongside the language, so they always describe what's actually built, and the site is rebuilt from them on every push to main.

## License

MIT
