---
title: Faster rebuilds
description: What Calx checks, makes and compiles again after an edit, counted, and eight ideas for doing less, each with a decision and why.
---

# Faster rebuilds: what was looked at

What Calx does again after an edit, counted, and eight ideas for doing less. [tests/basics/rebuild_counts.calx](../../tests/basics/rebuild_counts.calx) makes the program, edits it and fails when a count changes. They're of functions checked and files compiled, not times, so how fast a computer is and how many processors it has don't change them. What any of the ideas would save in time wasn't measured. [Fast builds](../reference/command.md#fast-builds) has the times of a large program.

The program has 100 modules of eleven functions and a struct, each using two modules before it, and a `main` with a test for each: 1,201 functions. After each edit, `calx check`, `calx build` and `calx test --affected` run in one cache, in that order, so the last finds most of its C compiled.

| Edit | `check`: functions | `build`: functions | C files made | Compiled | Tests run |
| --- | --- | --- | --- | --- | --- |
| Everything, from an empty cache | 1,201 | 1,201 | 17 | 17 | 100 |
| Nothing | 0 | 0 | 0 | 0 | 0 |
| A body in the last module, which `main` alone uses | 11 | 66 | 1 | 1 | 1 |
| A body in the first module, which all use | 11 | 77 | 1 | 1 | 100 |
| A line above a module's functions | 11 | 66 | 1 | 1 | 50 |
| A parameter of the last module's function | 112 | 167 | 2 | 2 | 1 |
| A parameter of the first module's function | 1,201 | 1,201 | 17 | 3 | 100 |
| A field of the first module's struct | 1,201 | 1,201 | 17 | 3 | 99 |
| An import of the last module | 1,201 | 1,201 | 17 | 1 | 1 |
| That line taken out again | 11 | 66 | 1 | 0 | 50 |
| `@deterministic` on a function | 1,201 | 1,201 | 17 | 1 | 100 |
| A body, with that in the program | 1,201 | 1,201 | 17 | 1 | 1 |

`--release` gives the same, with `CALX_STUDY_RELEASE=1`. `CALX_STUDY_MODULES=400 CALX_STUDY_LARGE=1` adds 300 modules and one of 1,502 functions and 205 KB, 6,303 functions in all. The test has the numbers of the table above and fails when one changes, in a debug build. The table is then changed by hand. With these variables the test only prints the numbers, so the next table is what it printed once:

| Edit | `check`: functions | `build`: functions | C files made | Compiled |
| --- | --- | --- | --- | --- |
| Everything | 6,303 | 6,303 | 21 | 21 |
| A body in the last small module | 11 | 275 | 1 | 1 |
| A body in the large module | 1 | 376 | 1 | 1 |
| A line above the large module's functions | 1,502 | 1,502 | 4 | 4 |
| A parameter of the first module's function | 6,303 | 6,303 | 21 | 3 |

`test --affected` checks all of the program each time, and makes all of its C. It compiles what's new.

## Queries, a function at a time

**Now.** What's checked again is a module. In one over 64 KB, `check` looks at a function alone, and `build` at the functions that share its C file. A module whose interface changed takes all that import it with it, also through others. Everything is checked again when:

- an import changed
- more than half of the modules would be
- a declaration changed and the program has generic code that modules share, in a build
- the changed module, or one that its new interface reaches, defines or uses a library's attributes, or is imported by a module that defines one, also through others
- the program has something that's checked as a whole, as [below](#checking-types-moves-and-effects-again)

The program here has no generic code that modules share. With one generic function that modules in two C files use, a build after the edit of a parameter in the last module checks everything, not 167 functions.

**Counted.** A body: 11 functions of 1,201, or 1 of 6,303. A parameter of a function that one module and `main` call: all 1,201, though the three modules that name it have 123 between them.

**Decision: no.** A query for each function would save 10 checks after most edits, and record what each function asked for on every build. The case it's for is the changed signature. There the C shows what mattered, and 3 files of 17 are compiled, which is what takes the time. A module can hand on a type it got from another, so stopping sooner needs what each signature is made of, kept and compared. That's a change to the manifest, not another compiler, and it's the first to try if checking becomes what a build waits for.

## Names that stay the same

**Now.** A function goes by its module and name, not by its place in the file. Its body has a hash. The C has the line of each thing that can panic.

**Counted.** A line above everything: one file compiled and 50 of 100 tests run, though nothing they do changed. In the large module, 1,502 functions and 4 files.

**Decision: leave the lines in.** What a program says when it panics is part of what it does, and `@track_caller` gives it to the program itself, so a test that skipped such a change could be wrong. Taking them out means a table of lines beside the code, which would change the C of every program for the sake of edits that move code. What an edit moves back is found again: the line taken out compiled nothing.

## Looking only at what's used

**Now.** The bodies of unchanged modules aren't read: only what they declare is, from a file kept for that. A generic function is made once for each type it's used with.

**Counted.** 11 of 1,201 checked after an edit of one, so 1,190 aren't.

**Decision: no more than that.** Leaving out functions that nothing calls would leave out their errors. `calx check` and `calx test --affected` promise the same errors as always.

## Checking types, moves and effects again

**Now.** Types and moves go with the functions above. What a function may do follows its calls through the program, so a program with `@deterministic`, `@effects`, `@no_panic` or another such limit in it is checked whole. So is one that imports `std.schedule`, or has an attribute that asks for something to be used.

**Counted.** 1,201 functions for each edit once one function has `@deterministic`, against 11.

**Decision: keep it whole for those.** What each function does could be kept with its module, and only the way up from a changed one gone through again. It's worth it once programs that large use the attributes. Until then a full check can't miss a call that a kept summary could.

## Using again what was found

**Now.** Objects by a hash of their C, the programs linked from them, what attributes answered, what each module declares, and for `--affected`, what each test passed with.

**Counted.** Nothing is done for a program that didn't change, and nothing compiled for one that went back to what it was. `test --affected` compiled 4 files the first time, and 0 to 2 after an edit and a build.

**Decision: not the checked program itself.** Reading it back would have to be faster than checking it, and right for a compiler that changed. `--affected` needs the calls of every function, so it goes through the whole program. Those could be kept as well. They aren't, since a test that's left out by mistake costs more than the check.

**Found by this.** What the functions of a large module use is kept so that one can be checked alone. It was lost when the module was checked whole, so after a line above them all, the next edit of a body said that the others were never used, and the program didn't build. [tests/basics/incremental_large_module.calx](../../tests/basics/incremental_large_module.calx) has that.

## Making only the C that changed

**Now.** Only the files with a changed module are made. From 48 small modules up, they share files, and a large module has several.

**Counted.** 1 file of 17. It holds six modules, so a build checks 66 functions where `check` does 11.

**Decision: keep the groups.** With a file for each module, those 55 functions would be saved and a full build would start clang 101 times rather than 17.

## Passes side by side

**Now.** Files are read and parsed, functions checked and their C made, and clang run, on all processors.

**Counted.** The C is the same to the byte with 1 thread and with 6, which the test compares: 17 files, and 21 for the larger program.

**Decision: nothing to add.** What's left on one thread is small: declaring the names and working out types and signatures, which the rest needs first, planning the files, and looking for unused names.

## Linking only what changed

**Now.** lld links the whole program whenever an object changed, and not when none did. With `--release` it keeps the machine code of each file it optimized.

**Counted.** After an edit of one body, lld is given all 23 object files again, 17 of the program and 6 of the runtime, and 1 of them is new. The test checks that all but that one are the same. When the runtime was still 3 files, they were 3.2 MB on Windows in a debug build, of which the new one was 0.15 MB, and 2.5 MB with `--release`. There ThinLTO split the program in 19 parts, and made the machine code of 7 again, whether the body was in the last module or the first. How long a link takes wasn't measured for this.

**Decision: no.** Of 3.2 MB, 0.15 are new, so there's work to save. But lld doesn't link in steps. The ways around it, such as a library for each module, change what the program is.
