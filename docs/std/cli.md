---
title: std.cli
description: "@cli on a struct reads a program's command-line arguments into it: options, flags, arguments by place and lists, with --help written from its docs, as clap's derive and argparse do. On an enum, each variant is a command."
---

# `std.cli`

`@cli` on a struct reads the program's command-line arguments into it, as Rust's clap derive and Python's argparse do. Each field is an option named after it, its type says what it takes, and `--help` is written from the struct's and the fields' `///` docs. On an enum, each variant is a [command](#commands) with options of its own.

```calx
import std.cli.{cli, choices}

@choices
enum Format {
    Plain
    Json
}

/// Counts the lines in files.
@cli(name: "count")
struct Args {
    /// The files to read.
    @positional
    files: List<String>
    /// Count words too.
    @short("w")
    words: bool
    /// Stop after this many lines.
    @short("n")
    max_count: u32 = 100
    /// How to print the counts.
    format: Format = Format.Plain
    /// Where to write them, rather than standard output.
    out: String?
}

fn main() {
    let a = Args.parse_from(["notes.txt", "-w", "--max-count", "5", "--format=json"])!
    println("{a.files} {a.words} {a.max_count} {a.format == Format.Json} {a.out}")    // out: [notes.txt] true 5 true none
    print(Args.help())
    // out: Counts the lines in files.
    // out:
    // out: Usage: count [options] [files]...
    // out:
    // out: Arguments:
    // out:   [files]...                   The files to read.
    // out:
    // out: Options:
    // out:   -w, --words                  Count words too.
    // out:   -n, --max-count <MAX_COUNT>  Stop after this many lines. [default: 100]
    // out:       --format <FORMAT>        How to print the counts. [one of: plain, json] [default: plain]
    // out:       --out <OUT>              Where to write them, rather than standard output.
    // out:   -h, --help                   Print this help.
}
```

A real program calls `Args.parse()`, which reads its own arguments, prints the help for `--help` and ends with status 0, and for a mistake prints what's wrong and ends with status 2:

```
$ calx count.calx --max-count lots
error: `--max-count` takes an integer, not `lots`

Usage: count [options] [files]...

For more, try `--help`.
```

## Items

| Item | Does |
| --- | --- |
| `@cli`, `@cli(name: "...")` | On a struct: `T.parse()`, `T.parse_from(args)` and `T.help()`, from its fields. On an enum, the same, from its variants, which are [commands](#commands). `name` names the program in the help, which is [`std.env.program()`](env.md) otherwise |
| `@short("n")` on a field | Adds `-n` for it |
| `@positional` on a field | Makes it an argument by place, rather than an option |
| `@command` on a field | Takes the command, after the options, into an enum with `@cli` |
| `@choices` | On an enum whose variants hold no data: `T.from_choice(text)` and `T.choices()`, so a field can be one of its variants |
| `T.parse() -> T` | The program's arguments, read into a `T`. `--help` and mistakes end the program, as above |
| `T.parse_from(args: List<String>) -> T ! CliError` | `args` read the same way, with `--help` and mistakes given back as a `CliError`: for tests, and arguments from elsewhere |
| `T.help() -> String` | The help, as `--help` prints it |
| `CliError` | `message`, what's wrong or the help; `help`, whether it's the help; and `usage`, the usage line |

## Fields

| Field | On the command line |
| --- | --- |
| `name: String`, a number, or an enum with `@choices` | `--name value` or `--name=value`, once. Needed unless it has a default |
| `name: T?` | The same, but it can be left out, giving `none` |
| `name: List<T>` | `--name value` any number of times, in order |
| `name: bool` | A flag, `--name`, `true` when it's given |
| `@positional name: T` | The next argument by place. `T?` or a default makes it one that can be left out |
| `@positional name: List<T>` | The arguments by place that are left |

- An option is named after its field, with `-` for `_`: `max_count` is `--max-count`.
- Numbers are read with [`T.parse`](../reference/integers.md#parsing): any integer type, `f32` and `f64`. A value that isn't one, or is out of range, is a mistake that says what it takes.
- An enum's choices are its variants in kebab-case: `JsonLines` is `json-lines`.
- A field's `///` doc is its line of the help, with its default, and an enum's choices, after it. The struct's doc is the help's first paragraph.
- Short flags go together, `-wv`, and a short option's value can follow it, `-n5` or `-n 5`.
- `--` ends the options: every argument after it is by place, even one starting with `-`. `-` alone is by place too, as programs read it for standard input.
- An option given twice is a mistake, unless it's a list. So is an unknown one, which says which option it's close to, if any: "`--max-cont` isn't an option; did you mean `--max-count`?".

## Commands

`@cli` on an enum makes each variant a command, as argparse's subparsers and clap's `Subcommand` do. A variant `Name(T)`, for a struct `T` with `@cli`, reads the arguments after the command into a `T`, and a variant with no data takes none. A command is named after its variant in kebab-case, `show-version` for `ShowVersion`, and its line of the help is the variant's `///` doc, or the first paragraph of its struct's.

A field marked `@command`, of such an enum, takes the command in a struct with options of its own. Those go before the command, and the command's own after it. An optional one, `Command?`, can be left out, giving `none`.

```calx
import std.cli.{cli}

/// Lists the rigs.
@cli
struct ListArgs {
    /// Only the rigs whose names start with this.
    prefix: String?
}

/// Runs an adapter against the expected hashes.
@cli
struct ScoreArgs {
    /// The adapter to run.
    @positional
    adapter: String
    /// Stop at the first mismatch.
    strict: bool
}

@cli
enum Command {
    List(ListArgs)
    Score(ScoreArgs)
    /// Prints the runner's version.
    ShowVersion
}

/// Runs the rigs.
@cli(name: "rig")
struct Rig {
    /// The game version to run them against.
    version: String = "26.3"
    @command
    command: Command
}

fn main() {
    let r = Rig.parse_from(["--version", "26.1", "score", "fabric", "--strict"])!
    match r.command {
        Command.Score(s) => println("{r.version} {s.adapter} {s.strict}"),    // out: 26.1 fabric true
        _ => println("another"),
    }
    print(Rig.help())
    // out: Runs the rigs.
    // out:
    // out: Usage: rig [options] <command> ...
    // out:
    // out: Commands:
    // out:   list                     Lists the rigs.
    // out:   score                    Runs an adapter against the expected hashes.
    // out:   show-version             Prints the runner's version.
    // out:
    // out: Options:
    // out:       --version <VERSION>  The game version to run them against. [default: 26.3]
    // out:   -h, --help               Print this help.
    match Rig.parse_from(["score", "--help"]) {
        ok(_) => println("not reached"),
        err(e) => print(e.message),
    }
    // out: Runs an adapter against the expected hashes.
    // out:
    // out: Usage: rig score [options] <adapter>
    // out:
    // out: Arguments:
    // out:   <adapter>     The adapter to run.
    // out:
    // out: Options:
    // out:       --strict  Stop at the first mismatch.
    // out:   -h, --help    Print this help.
}
```

- `Command.parse()` reads a command by itself, for a program with no options of its own before it.
- The command is the first argument by place, so a struct with a `@command` field has no `@positional` ones.
- A command's help, `rig score --help`, and its mistakes name it after the program: `Usage: rig score [options] <adapter>`.
- A variant can hold an enum with `@cli` too, for commands of commands, as `git remote add`.
- Leaving the command out is a mistake that lists the commands, and a command that isn't one says which it's close to, if any: "`scroe` isn't a command; did you mean `score`?".

## What it refuses

`@cli` refuses a struct it can't read, with why, at the `@cli`:

- A generic struct, and a field of any other type, such as a tuple or a map.
- A `bool` that's optional, a list or by place, or that starts `true`: a flag is `false` until it's given, so name it for what giving it does, such as `--no-color`.
- `@short("h")`, and a field named `help`: `-h` and `--help` are the help's. Two fields with one letter.
- An argument by place after a list by place, and one that's needed after one that isn't.
- An enum field whose enum has no `@choices` is an error in the code `@cli` writes, that the enum has no `from_choice`. Give it `@choices`.
- On an enum: a generic one, and a variant with fields, or with more than one thing in it, or one that isn't a struct or an enum. A variant's struct with no `@cli` is an error in the code `@cli` writes, that it has no `cli_parse`.
- A `@command` field that's a list, has a default, is by place or has `@short`, two of them, and one beside a field by place.
- `@cli` on a function.

## How it works

`@cli` is an [attribute](../reference/attributes.md), written in Calx with [`std.meta`](meta.md). The code it writes builds a `CliParser` with a line for each field, runs it over the arguments, then reads each field from what it found, with the field's own type's `parse` or its enum's `from_choice`. For a command, the parser stops at it, and the command's own type reads the arguments after it, with `cli_parse`. `calx expand` shows that code, which is ordinary Calx. Reading the arguments happens once, as the program starts, so it's written to be clear rather than fast.
