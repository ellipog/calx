# `calxc` — Greenfield Self-Hosted Native Calx Compiler

`calxc` is a **100% greenfield, from-scratch native compiler for Calx, written in pure Calx**.

- **Zero LLVM, zero Clang, zero `lld` / `link.exe`, zero C transpilation, zero CRT.**
- **Zero shared code** with the legacy C++ compiler in `compiler/`.
- The legacy compiler in `compiler/` is preserved untouched as:
  1. **Stage-0 bootstrap** (builds `calxc_stage1` from `calxc/src/main.calx`), and
  2. **Differential parity oracle** (`calxc verify` runs both `calxc` and legacy `calx` side-by-side to catch compiler errors and assert identical outputs and exit codes).

## Pipeline

```
Source (.calx)
  -> token.calx   (single-pass flat-array lexer, escapes + string interpolation)
  -> ast.calx     (dense u32-indexed arena AST pool — zero pointer chasing)
  -> parser.calx  (recursive descent + Pratt precedence parser + file:line:col diags)
  -> ir.calx      (flat cache-resident SSA IR: dense ValueId / InstId / BlockId)
  -> lower.calx   (module loader + type checker + AST -> flat SSA IR lowering)
  -> opt.calx     (in-memory SSA optimizer: constant folding, strength reduction,
                   mem2reg/copy-prop, CSE, inlining, DCE, loop BCE)
  -> x64.calx     (linear-scan regalloc + raw x86-64 encoder + native micro-runtime)
  -> pe.calx      (direct Windows PE32+ .exe linker/emitter -> KERNEL32.dll IAT)
  -> elf.calx     (direct Linux x86-64 ELF64 static executable emitter -> raw syscalls)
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
