---
title: std.build_info
description: What a program was built from, the commit, branch and Calx version, and when, so a server or a crash report can say which build it is.
---

# `std.build_info`

What the program was built from, so a server's version command, a log or a crash report can say which build it is. The compiler finds it as it builds the program: nothing has to be set up or passed to it.

```calx
import std.build_info.{build_info}

fn version() -> String {
    let b = build_info()
    let mode = if b.release { "release" } else { "debug" }
    let changes = if b.changed { ", with changes" } else { "" }
    return "{b.commit}{changes} on {b.branch}, a {mode} build by Calx {b.calx_version}"
}

fn main() {
    // Such as `3f1c...e2 on main, a release build by Calx 0.1.0-nightly.202612220915`.
    println("{version().ends_with(build_info().calx_version)}")    // out: true
}
```

`build_info()` gives a `BuildInfo`:

| Field | Is |
| --- | --- |
| `calx_version: String` | The version of the Calx that built the program, as `calx --version` gives it |
| `calx_commit: String` | The commit that Calx was built from, or empty where it was built from source |
| `release: bool` | Whether it's a [release build](../reference/command.md#build-modes) |
| `built_ms: i64` | When it was built, in milliseconds since 1970 |
| `commit: String` | The commit checked out in the git repository the main file is in, in full |
| `branch: String` | The branch checked out, or empty where a commit is, with no branch. Bytes of its name that aren't UTF-8 are U+FFFD |
| `changed: bool` | Whether files git tracks in the repository had changes that weren't committed |

- **Outside a repository,** or without `git` on PATH, `commit` and `branch` are empty and `changed` is `false`. So they are where git won't read the repository, as one another user owns, in `calx eval` and in an attribute's code. `commit` is empty in a repository with no commit yet.
- **In a git hook,** or in what `git rebase --exec` runs, they're still those of the repository the main file is in.
- **Files git doesn't track are no change.** A module that's new and not added to git yet isn't one either.
- **It's never out of date.** A build after a commit, a change of branch or an edit to a tracked file links the program again with what's true then, though no code changed. The compiled code is reused. That's why it's a module of its own: a program that only wants to know whether the code is the same uses [`build_id`](build.md), which stays the same.
- **The time is when this program was made.** Building again with nothing changed gives the program from before, with its time.
- **For a build that comes out the same on any day,** set `SOURCE_DATE_EPOCH` to the time it should have, in seconds since 1970, as [other compilers](https://reproducible-builds.org/docs/source-date-epoch/) read it.
- **No path, user name or machine name is in it.** The commit and the branch's name are, so leave them out of what a program shows people who shouldn't see them.

`std.build_info` is written in Calx: [std/build_info.calx](../../std/build_info.calx). What it reads comes from the compiler's [build](../reference/command.md).
