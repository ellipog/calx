# The Calx compiler

`calx` is written in C++20 and turns a `.calx` file into C, which clang compiles and links against the runtime in [`../runtime`](../runtime). The language it accepts is described in the [reference](../docs/README.md#reference).

## Pipeline

| Stage | Files | Does |
| --- | --- | --- |
| Sources | `source.h`, `source.cpp` | Loads files, maps offsets to lines and columns, and collects and prints diagnostics, as text or as JSON lines for editors |
| Lexer | `lexer.h`, `lexer.cpp` | Turns text into tokens, and records which tokens start a line, since lines end statements |
| Parser | `parser.h`, `parser.cpp`, `ast.h` | Builds the syntax tree for a whole file. It parses every planned feature, so the checker can say which ones aren't built yet |
| Modules | `modules.h`, `modules.cpp`, `packages.h`, `packages.cpp` | Finds and parses every module the main file imports, from its folder, the packages in `calx.toml` and `std` |
| Attributes | `expand.h`, `expand.cpp` | Builds and runs the attributes a library defines, and adds the code they write to the program. `calx expand` shows it |
| Checker | `check.h`, `check.cpp`, `types.h`, `types.cpp` | Resolves names, gives every expression a type, folds constants and applies the strictness rules (D63). It writes what it finds into the tree, such as each call's kind and each name's target |
| Moves | `moves.h`, `moves.cpp` | Follows each value that isn't `Copy` through its function: reports a use after it moved away, and records in the tree what's dropped where |
| Effects and contracts | `effects.h`, `effects.cpp`, `contracts.h`, `contracts.cpp`, `contracts_runtime.cpp` | Follows what a function calls, and refuses one that does what its `@effects` leaves out or its `@no_alloc` and the like forbid. Contracts are judged from the C the emitter writes, and `contracts_runtime.cpp` says what each function of the runtime does |
| Emitter | `emit.h`, `emit.cpp` | Writes one C file from the checked tree, keeping Java's evaluation order and semantics |
| Loops for vectors | `strided.h`, `strided.cpp` | With `CALX_STRIDED=1`, proves the indexes of a loop in range before it, so its body has no checks and clang can make vectors of it |
| Driver | `toolchain.h`, `toolchain.cpp`, `main.cpp` | Finds clang, caches objects and executables, runs clang in parallel and links (D64) |
| Language server | `lsp.h`, `lsp.cpp`, `index.h`, `index.cpp`, `cursor.h`, `cursor.cpp`, `builtins.h`, `builtins.cpp`, `jsonrpc.h`, `jsonrpc.cpp` | `calx lsp`. Checks an open file as `calx check` does, keeps what each name in it is (`Index`) and frees the rest, and answers the editor from that. For completion it checks the text with a marker at the cursor, which the checker reports from (`Completion`) |
| Shortcuts | `record.h`, `record.cpp`, `incr.h`, `incr.cpp` | Goes straight to the program an earlier build made when nothing it read has changed, or else checks and emits only the modules a change reaches |
| Affected tests | `affected.h`, `affected.cpp` | What each test ran, so `calx test --affected` runs only those an edit reaches |
| Analysis | `analyze.h`, `analyze.cpp` | `calx analyze`: where a program allocates, copies and waits, and what clang says of its loops |

`tests/basics/stages.calx` takes one small program through them, and sees what each makes or refuses.

Everything the tree points at lives in one arena per compile (`common.h`), and names are interned, so comparing two names compares two integers.

## Rules for the code

- **Errors don't cascade.** After an error, mark whatever it touched as used and give it the error type, so each mistake gets one message. `is_bad(t)` checks for the error type before reporting anything about it.
- **Messages say what to write.** An error names the fix when there's one, such as "declare it with `let`". Messages use backticks for code and say "an `i64`", not "a `i64`" (`a_type`).
- **Java's semantics live in the emitter and the runtime**, never in clang's defaults. Integer arithmetic goes through unsigned types, division through helpers that check for zero and `MIN / -1`, and float conversions through range checks.
- **Where two parts of a text each write code, join them with `InOrder() << ... << ...`**, never with `+` or as two arguments of one call. C++ leaves open which of those is worked out first, and a part has to know what the ones before it hold (CLX-905).
- **Every feature comes with tests and a reference page** (D40, D41). The examples in the reference are tests too.

## Building

```sh
cmake -S compiler -B build/compiler -G Ninja -DCMAKE_CXX_COMPILER=clang++
ninja -C build/compiler
```

`calx run tests/run.calx` runs the tests with the compiler that runs it, so `build/compiler/calx run tests/run.calx` tests the one just built. After `--`, `--modes debug,release` runs each test in both build modes, a path runs the tests in a folder or one file, and `-j N` runs N commands at once, where it's as many as there are processors otherwise.

## Tests

Tests are `.calx` files under [`../tests`](../tests), plus every `calx` code block in the reference docs. Comments on a line say what that line must do:

| Comment | Means |
| --- | --- |
| `// out: text` | The program prints this line. The lines are matched in order |
| `// error: message` | Compiling fails with an error on this line whose message contains `message`. The file must produce exactly these errors |
| `// panic: message` | The program panics on this line, with exit status 101 and this message |

Each program's temporary folder, TMP and TEMP on Windows and TMPDIR elsewhere, is one of its own in its test's folder, and a test that leaves anything there fails: a folder `fs.temp_dir()` gives is the program's to remove, with `fs.remove_dir_all`. The full list of comments, and the rest of what the runner checks, is at the top of [`tests/run.calx`](../tests/run.calx).

## Debugging the output

`calx emit-c file.calx` prints the C. It has `#line` directives, so a debugger steps through the Calx source. `--no-line` leaves them out, for reading the C itself.
