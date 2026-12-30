# `calxc` — Greenfield Self-Hosted Native Calx Compiler

`calxc` is a **100% greenfield, from-scratch native compiler for Calx, written in pure Calx**.

- **Zero LLVM, zero Clang, zero `lld` / `link.exe`, zero C transpilation, zero CRT.**
- **Zero shared code** with the legacy C++ compiler in `compiler/`.
- The legacy compiler in `compiler/` is preserved untouched as:
  1. **Stage-0 bootstrap** (builds `calxc_stage1` from `calxc/src/main.calx`), and
  2. **Differential parity oracle** (`calxc verify` runs both `calxc` and legacy `calx` side-by-side to catch compiler errors and assert identical outputs and exit codes).

## Pipeline (19 Modules in `calxc/src/`)

```
Source (.calx)
  -> main.calx     (CLI driver: build/run/test/check/verify/eval/fmt/new/clean/serve/emit-c/doctor,
                    PE resource & PDB post-processing, parallel [c] companion DLL builder)
  -> token.calx    (single-pass flat-array lexer, escapes + string interpolation)
  -> ast.calx      (dense u32-indexed arena AST pool — zero pointer chasing)
  -> sealed.calx   (what a `--sealed` build takes from which folder)
  -> parser.calx   (recursive descent + Pratt precedence parser + file:line:col diagnostics)
  -> attr.calx     (compile-time @attribute expansion via std.meta + cached native runners)
  -> check.calx    (semantic check options & safety/library/plugin mode validation)
  -> ir.calx       (flat cache-resident SSA IR: dense ValueId / InstId / BlockId)
  -> lower.calx    (module loader + type checker + safety/borrow checks + AST -> flat SSA IR)
  -> opt.calx      (in-memory SSA optimizer: constant folding, strength reduction,
                    mem2reg/copy-prop, CSE, inlining, DCE, loop BCE)
  -> rt_float.calx (pure-Calx IEEE-754 float formatting/parsing & math helpers for native runtime)
  -> x64.calx      (linear-scan regalloc + raw x86-64 encoder + native micro-runtime)
  -> arm64.calx    (AArch64 register allocator + raw ARM64 machine-code encoder)
  -> pe.calx       (direct Windows PE32+ .exe/.dll + COFF static/import .lib emitter)
  -> elf.calx      (direct Linux x86-64 ELF64 executable, .so, and static .a emitter)
  -> macho.calx    (direct macOS Mach-O 64-bit ARM64/x86-64 & Linux ARM64 ELF64 emitter)
  -> wasm.calx     (direct WebAssembly wasm32 binary module emitter)
  -> cheader.calx  (strict C99/C++ header emitter for --cdylib / --staticlib / --plugin)
  -> cache.calx    (3-level parallel build cache: whole-program artifacts, binary ASTs, [c] DLLs)
```

## Usage

```bash
# Build calxc Stage-1 with the legacy Stage-0 compiler:
./build/compiler/calx build --release calxc/src/main.calx -o build/calxc/calxc.exe

# Compile a Calx program directly to a native Windows .exe (zero Clang/LLVM/linker):
./build/calxc/calxc.exe build tests/basics/hello.calx -o hello.exe --timings

# Compile & run directly:
./build/calxc/calxc.exe run tests/basics/hello.calx

# Cross-compile directly to a standalone Linux x86-64 ELF64 binary:
./build/calxc/calxc.exe build tests/basics/hello.calx -o hello --target linux-x64

# Inspect optimized flat SSA IR:
./build/calxc/calxc.exe build tests/basics/hello.calx --emit-ir

# Differential check against the legacy compiler (compile errors + stdout + exit code):
./build/calxc/calxc.exe verify tests/basics/hello.calx
```

The verifier builds the input separately with each compiler and compares standard output byte for byte and the exit status. Two source rejections count as agreement. A missing tool or file, a failed link, and a program that exits with status 1 are distinct from source rejections. Use `--release` for release builds of both programs. Use `CALX_LEGACY` to select the reference compiler. Each program runs in the caller's working directory with the same executable path. Use test programs that are safe to run twice.

A self-built Windows compiler needs the Calx runtime for verification. If it cannot find the DLL, it builds one using the runtime sources and Clang. A standalone native build can still run without the DLL.

The shared runtime uses ordinary threads. `std.schedule` needs instrumentation from the C++ compiler. Build scheduled tests with `calx`.

## Sealed builds

`--sealed` and `--trust-package DIR` have the rules of [calx's](../docs/reference/unsafe.md#sealed-builds-sealed), for `build`, `check` and `emit-c`. calxc also has some of its own, each an error:

- An untrusted package's calx.toml has only `[package]` and `[dependencies]`, with strings, numbers, `true`, `false` and lists of strings without escapes, and each dependency as `name = { path = "folder" }`.
- Two packages can't have modules a program imports by the same name.

It finds std in `CALX_HOME`, with itself or in `~/.calx`, never in the folder it's started in or around the source. Whole programs aren't cached. `tests/packages/sealed.calx` tests both compilers: `CALX=build/calxc/calxc calx run tests/packages/sealed.calx`.

## C on Linux

A Linux x64 program that calls no C is a static executable. One that calls a C function, opens a library with `std.c.CLibrary` or needs the Calx runtime (files, processes, threads and most of `std`) is linked dynamically, with glibc, each `@link` or `-l` library, and `libcalx_rt.so` when it needs the runtime.

- `libcalx_rt.so` is looked for beside the program, then where calxc had it. To give a program to someone else, put the file beside it.
- calxc uses the file `CALX_RT_SO` names, or a `libcalx_rt.so` beside itself. Without either it builds one from `runtime/` with clang (`CALX_CC`) the first time, and keeps it in its cache.
- A library is looked for in the `-L` folders, then the system's. The program finds it beside itself, then in the folder it was linked from.
- C functions and `CLibrary` don't work yet in Linux libraries, or in macOS and Linux arm64 output. Building one that uses them is an error.

## The runtime on Windows

A Windows program that needs the Calx runtime (files, processes, threads and most of `std`) finds it in `calx_rt.dll`, beside the program or on the `PATH`, then where calxc had it. To give a program to someone else, put the file beside it. Without it, the program says so and ends with 127.

calxc uses the file `CALX_RT_DLL` names, or a `calx_rt.dll` beside itself or in `~/.calx/runtime` or `~/.calx/bin`. Without any it builds one from `runtime/` with the clang calx installs, or `CALX_CC`, the first time a program needs it, and keeps it in its cache. That clang has to be one with mingw-w64, as calx's is. Only calxc on Windows builds it.
