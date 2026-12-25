---
title: std.sqlite
description: SQLite databases as Python's sqlite3 reads and writes them, with SQLite built in - Database.open, execute, execute_many, query, query_records, transactions, prepared statements, Value.
---

# `std.sqlite`

SQLite databases, the way Python's `sqlite3` reads and writes them: a file or `:memory:`, SQL run with `?` parameters, and rows of SQLite's five kinds of value. SQLite 3.54.1 is built into the program, so there's nothing to install, and every system has the same SQLite.

```calx
import std.sqlite.{Database, SqliteError, Value}

fn main() ! SqliteError {
    let db = try Database.open(String(":memory:"))
    _ = try db.execute(String("CREATE TABLE mobs (name TEXT, hp INTEGER)"))
    _ = try db.execute(String("INSERT INTO mobs VALUES (?, ?)"), [Value.Text(String("zombie")), Value.Int(20)])
    let rows: List<List<Value>> = [[Value.Text(String("witch")), Value.Int(26)], [Value.Text(String("bat")), Value.Int(6)]]
    _ = try db.execute_many(String("INSERT INTO mobs VALUES (?, ?)"), rows)
    for row in try db.query(String("SELECT name, hp FROM mobs WHERE hp > ? ORDER BY hp"), [Value.Int(10)]) {
        println("{row[0]} has {row[1]}")
    }
    // out: zombie has 20
    // out: witch has 26
}
```

The first program on a machine to use `std.sqlite` waits about 12 seconds while SQLite compiles into the [cache](../reference/command.md), once for debug builds and once for release ones. After that it links from there, and SQLite adds about 1.6 MB to a program.

## Values

| `Value` | SQLite | Python |
| --- | --- | --- |
| `Null` | `NULL` | `None` |
| `Int(i64)` | `INTEGER` | `int` |
| `Real(f64)` | `REAL` | `float` |
| `Text(String)` | `TEXT` | `str` |
| `Blob(List<u8>)` | `BLOB` | `bytes` |

A column gives back the kind its value was stored as, which SQLite decides from the value and the column's type, as it does for Python. `as_int()`, `as_real()`, `as_text()` and `as_blob()` give the value if it's that kind, and `as_real` takes an `Int` too. `is_null()` says whether it's `Null`. Printed, a value is `NULL`, the number, the text as it is, or a blob as SQL writes one, `x'CAFE'`.

Text that isn't UTF-8, which SQLite stores as it's given, comes back with U+FFFD for each piece that isn't, as Python's `errors="replace"` reads it. Python fails on it unless its `text_factory` is changed.

## The database

| Method | Does |
| --- | --- |
| `Database.open(path, no_follow = false, restricted = false)` | Opens the file, making it if nothing is there. `:memory:` is a new database in memory. Python's `sqlite3.connect` |
| `Database.open_read(path, no_follow = false, restricted = false)` | Opens the file only to read. It fails if nothing is there, and so does SQL that would change it |
| `db.execute(sql, params = [])` | Runs one statement, with `params` for its `?`s in order. Gives the rows an `INSERT`, `UPDATE` or `DELETE` changed, or 0 for any other statement, as Python's `rowcount` does |
| `db.execute_many(sql, rows)` | Runs one statement once for each list of values, as `executemany` does, and gives the rows changed in all. Outside a transaction it makes one of its own, so if a row fails, none are written |
| `db.execute_script(sql)` | Runs every statement in `sql`, as `executescript` does, for a schema or a dump |
| `db.query(sql, params = [])` | The rows, each a list of its columns' values. `execute(...).fetchall()` |
| `db.query_one(sql, params = [])` | The first row, or `none`. `execute(...).fetchone()` |
| `db.query_records(sql, params = [])` | The rows, each a `LinkedMap` from the columns' names to their values, as `sqlite3.Row` reads them by name |
| `db.prepare(sql, strict: false)` | The statement, prepared, to go through by hand ([below](#statements)) |
| `db.begin()`, `db.commit()`, `db.rollback()` | A transaction: what runs between `begin` and `commit` is saved together or not at all |
| `db.in_transaction()` | Whether one is open, Python's `in_transaction` |
| `db.last_insert_id()` | The rowid of the last row an `INSERT` added, Python's `lastrowid` |
| `db.backup(target)` | Copies the whole database into the open database `target`, in place of what it holds, as Python's `Connection.backup` does ([below](#copying-a-database)) |
| `db.start_backup(target)` | Starts that copy, to make a few pages at a time |
| `db.close()` | Closes it, rolling back a transaction left open |
| `version()` | The SQLite that's built in, `3.54.1`, Python's `sqlite3.sqlite_version` |

`Database.open(path, no_follow: true, restricted: true)` combines two independent controls:

- `no_follow` passes `SQLITE_OPEN_NOFOLLOW` for the database path. On Windows the bundled SQLite filesystem layer can't enforce it, so the open fails with code 14. Use a trusted directory and check journal, WAL and shared memory paths separately. This doesn't confine paths to a directory.
- `restricted` keeps temporary tables in memory and installs a fixed SQLite authorizer before any caller SQL runs. It denies `ATTACH`, `DETACH`, all pragmas, and creating or dropping virtual tables. This also blocks both `VACUUM` and `VACUUM INTO`, since SQLite uses `ATTACH` internally for both. A denial gives code 23 (`SQLITE_AUTH`). The same rules apply to scripts and prepared statements. They don't limit reads or changes to ordinary tables, CPU, memory or result size.

`Database` is a [handle](../reference/ownership.md#handles): it can't be copied, and it's open until `close` or until the program ends. A failure is a `SqliteError`, with SQLite's extended result `code` and its `message`, which is what Python's exception says. Calls that can't run fail too: SQL with more than one statement in `execute`, as Python refuses it, or the wrong number of values for the parameters.

```calx
import std.sqlite.{Database, SqliteError, Value}

fn main() ! SqliteError {
    let db = try Database.open(String(":memory:"))
    try db.execute_script(String("CREATE TABLE players (name TEXT PRIMARY KEY, level INTEGER); INSERT INTO players VALUES ('Ann', 3);"))
    match db.execute(String("INSERT INTO players VALUES (?, ?)"), [Value.Text(String("Ann")), Value.Int(5)]) {
        ok(n) => println("added {n}"),
        err(e) => println("{e.code}: {e}"),    // out: 1555: UNIQUE constraint failed: players.name
    }
    try db.begin()
    _ = try db.execute(String("UPDATE players SET level = level + 1"))
    try db.rollback()
    for p in try db.query_records(String("SELECT name, level FROM players")) {
        println("{p["name"]} is level {p["level"]}")    // out: Ann is level 3
    }
}
```

## Connection limits

`try db.set_busy_timeout(100)` asks SQLite to wait up to 100 ms for a lock before returning `SQLITE_BUSY` (5). Both open methods default to 5000 ms. Zero disables waiting. SQLite can return busy sooner to avoid deadlock. This timeout is independent of the progress handler, which doesn't run while SQLite sleeps.

Import `Limit` from `std.sqlite`. `try db.set_limit(Limit.Column, 64)` returns the previous `i32` limit, like Python's `setlimit`. `db.limit(Limit.Column)` reads the effective value. SQLite clamps requests to its compiled maximum and enforces a minimum of 30 bytes for `Length`. Negative limits and timeouts fail with code 21.

| Limit | What it bounds |
| --- | --- |
| `Limit.Length` | Bytes in a string, blob or encoded row |
| `Limit.SqlLength` | Bytes of SQL in a statement |
| `Limit.Column` | Columns in a table or result, and terms in lists such as `ORDER BY` |
| `Limit.VdbeOp` | Instructions SQLite can allocate for a compiled program. Exceeding it gives `SQLITE_NOMEM` (7), not an interruption |
| `Limit.VariableNumber` | Highest parameter number, so `?100` needs at least 100 |
| `Limit.ExprDepth` | How deeply an expression nests, 1000 at most: `1+1+1` is 3 deep. Exceeding it gives `SQLITE_ERROR` (1) |

Set limits before preparing SQL. Changing a limit clears the statement cache but doesn't recompile statements you already hold. Use `set_progress` to bound instructions executed, including repetitions in a loop.

## Cancelling work

`db.set_progress(instructions: 50000, timeout_ms: 500)` starts a connection-wide budget and gives a `Cancellation` handle. It takes three limits, and work stops at the first one it reaches:

| Limit | What it bounds |
| --- | --- |
| `instructions` | The instructions SQLite runs |
| `timeout_ms` | The time that passes |
| `cpu_ms` | The time the thread that calls `set_progress` runs, as a [`ThreadClock`](time.md) counts it. Waiting for the disk or for a processor doesn't use it up |

Any of them can be omitted or zero for no limit. With none, only `cancel()` interrupts work. The handle can move to another thread, not the database or its statements.

On a busy machine a short query can take longer than its `timeout_ms` without doing much. To stop queries that work too long, limit `cpu_ms`, and give `timeout_ms` a larger number for those that wait: `db.set_progress(timeout_ms: 5000, cpu_ms: 500)`.

```calx
import std.sqlite.{Database, SqliteError, Value}

fn main() ! SqliteError {
    let db = try Database.open(":memory:")
    _ = try db.set_progress(instructions: 5000)
    let sql = String("WITH RECURSIVE seq(x) AS (VALUES(1) UNION ALL SELECT x+1 FROM seq WHERE x<?) SELECT sum(x) FROM seq")
    match db.query_one(sql, [Value.Int(1000000)]) {
        ok(row) => println("{row}"),
        err(e) => println("{e.code}"),    // out: 9
    }
    db.clear_progress()
    try db.close()
}
```

The budget covers preparation and execution, including scripts, cached statements and successive calls to `step`. It lasts until `clear_progress()`, another `set_progress`, close or an interruption (`SqliteError.code` 9, `SQLITE_INTERRUPT`). Clear it after a successful query or other error if the next query shouldn't share it. Dropping the handle leaves the limits in place. Calling `cancel()` on an old handle never affects a new budget, even after close.

SQLite checks progress cooperatively. The instruction limit counts approximate VM steps, not rows. Cancellation and the time since installation, passed or run, are checked before preparation and execution and about every 1,000 steps during long queries. They don't interrupt a lock wait, a single slow operation or result copying. An interruption doesn't guarantee that a write hasn't taken effect. Check `in_transaction()` before rolling back.

## Copying a database

A database that's open can't be copied safely as a file: a write may land between two reads of it, and what's in its journal or log belongs to it too. On Linux and macOS, closing the file again also drops the locks SQLite holds on it in the same process. `db.backup(target)` copies it as it is at one moment.

`db.start_backup(target)` makes the same copy a few pages at a time, so a program with a large database can do other work between the steps. It gives a `Backup`, a handle that keeps `target` until it's done:

```calx
import std.sqlite.{Database, SqliteError}

fn main() ! SqliteError {
    let db = try Database.open(":memory:")
    try db.execute_script("CREATE TABLE mobs (name TEXT); INSERT INTO mobs VALUES ('zombie');")
    let copy = try db.start_backup(try Database.open(":memory:"))
    while try copy.step(1) {
        println("{copy.remaining()} of {copy.pages()} pages left")    // out: 1 of 2 pages left
    }
    let target = copy.finish()
    println("{try target.query("SELECT name FROM mobs")}")    // out: [[zombie]]
}
```

| Method | Does |
| --- | --- |
| `step(pages: -1) -> bool` | Copies up to `pages` more pages, or all that are left for -1, and gives whether there are more. The copy is whole once it gives `false` |
| `pages()`, `remaining()` | How many pages the database had at the last step, and how many of them that step left to copy |
| `finish() -> Database` | Ends the copy and gives back `target`. Before the copy is whole, `target` is as it was before it began |

Between the steps:

- What the same connection writes goes into the copy too, and the copy carries on. While that connection has a transaction open that writes, `step` fails with code 5 (`SQLITE_BUSY`). Try it again after the commit.
- What another connection or another program writes makes the copy start over at the next step, and so does any write to a database in memory. `step()` without a number copies the rest in one go, with the database locked against other writers until it's done, unless it has a write-ahead log.
- No lock is held on the database, so others can write to it.

A step also fails with code 5 when another connection holds a lock for longer than the busy timeout. It can be tried again. After any failure but codes 5 and 6, the copy can't be finished.

## Differences from Python

- **Each statement is its own transaction** unless it's between `begin` and `commit`, as with Python 3.12's `autocommit=True`. Python's default opens a transaction before an `INSERT`, `UPDATE` or `DELETE` and waits for a `commit`, so a script that forgets it loses its changes. A program that writes many rows one at a time puts them between `begin` and `commit`, which is much faster, since SQLite then waits for the disk once instead of once a row. `execute_many` does that by itself.
- **Strings are in single quotes.** SQLite is built as its authors advise, so `"name"` is always a column's name. Where there's no column with that name, it's an error, where SQLite's default reads it as the string `'name'`.
- **Parameters are given in order.** A statement's `:name`, `@name` and `$name` parameters are numbered in the order they're written, and [`Statement.parameter`](#statements) gives the number for a name.

## Statements

`statement.is_read_only()` asks SQLite whether the statement makes no direct database changes, without running it. Check before `step`: a `SELECT` is read-only, but `INSERT ... RETURNING` writes even though it returns rows. This isn't authorization. Transaction control and calls to functions with side effects can still be classified as read-only.

`db.prepare(sql)` gives a `Statement`, the quickest way to run SQL many times or to read many rows, since nothing is made for a value it doesn't need. Values are bound to its parameters, numbered from 1 as SQL's `?1` numbers them. `step` runs it to each row in turn, and the column methods read that row, with columns numbered from 0. It's a handle too, given back with `finish`.

`db.prepare(sql, strict: true)` allows only spaces, tabs, line feeds, carriage returns and form feeds after the statement SQLite parsed. For example, `SELECT ';' /* note */;` is valid, but `SELECT 1; -- note` gives code 21 (`SQLITE_MISUSE`), even if the same SQL was cached by a default call. Without a terminating semicolon, SQLite consumes a trailing comment as part of the statement. By default, comments after the terminator are allowed too. Both modes reject a second statement.

Strict preparation checks the tail before applying a `PRAGMA`.

Function values have no default arguments. If you use `let f = Database.prepare`, call `f(db, sql, false)` instead of `f(db, sql)` to keep the default behavior.

| Method | Does |
| --- | --- |
| `bind_int(i, v)`, `bind_real(i, v)`, `bind_text(i, v)`, `bind_blob(i, v)`, `bind_null(i)` | Binds a value to parameter `i`. SQLite copies text and bytes |
| `bind(i, value)`, `bind_all(values)` | Binds a `Value`, or values to all the parameters in order |
| `parameters()`, `parameter(name)` | How many parameters there are, and the number of the one written `name`, such as `:id` |
| `step() -> bool` | Runs it to its next row, and gives whether there's one. At the end it's ready to run again, with the same values or new ones |
| `column_type(col)` | The cell's storage class: `ColumnType.Null`, `.Int`, `.Real`, `.Text` or `.Blob` |
| `column_bytes(col) -> usize ! SqliteError` | Byte count for text or a blob, 0 for numbers and `NULL` |
| `int(col)`, `real(col)`, `text(col)`, `blob(col)` | The column, converted as SQLite converts it: `int` of text is the number it starts with, and `text` of `NULL` is empty |
| `value(col)`, `is_null(col)`, `row()` | The column as a `Value`, whether it's `NULL`, and the whole row |
| `columns()`, `column_name(col)`, `column_names()` | How many columns there are, and their names |
| `run()`, `run_with(values)` | Runs it to its end, after binding `values`, and gives the rows changed |
| `rows()` | Every row from where it is, as `query` gives them |
| `reset()`, `clear()` | Starts it again from the first row, keeping the values, and unbinds them all |
| `finish()` | Gives it back to the database |

A column past the last panics, since that's a mistake in the program, where SQLite would give `NULL`.

After `step()` returns `true`, check `column_type(col)` first, then `try statement.column_bytes(col)`, before reading the cell. SQLite doesn't guarantee the original storage class after a conversion. The type distinguishes `NULL` from empty text and empty blobs even though all three have zero bytes.

Neither check copies the value into Calx. If SQLite runs out of memory converting UTF-16 text to UTF-8, `column_bytes` fails with `SQLITE_NOMEM` (7) instead of returning zero. Text counts bytes in SQLite's UTF-8 representation, including embedded NULs and invalid bytes but not the trailing terminator. If the cell fits your byte budget, `blob(col)` copies those bytes unchanged, even for text. Use it to validate UTF-8 yourself: `text(col)` and `value(col)` replace invalid sequences in text.

```calx
import std.sqlite.{Database, SqliteError}

fn main() ! SqliteError {
    let db = try Database.open(String(":memory:"))
    _ = try db.execute(String("CREATE TABLE blocks (x INTEGER, y INTEGER, kind TEXT)"))
    try db.begin()
    let put = try db.prepare(String("INSERT INTO blocks VALUES (?, ?, ?)"))
    for x in 0..4 {
        try put.bind_int(1, i64(x))
        try put.bind_int(2, 64)
        try put.bind_text(3, String(if x % 2 == 0 { "stone" } else { "dirt" }))
        _ = try put.run()
    }
    put.finish()
    try db.commit()
    let find = try db.prepare(String("SELECT x, kind FROM blocks WHERE kind = :kind ORDER BY x"))
    try find.bind_text(find.parameter(String(":kind")) ?? 1, String("stone"))
    while try find.step() {
        let bytes = try find.column_bytes(1)
        println("{find.int(0)} {find.text(1)} {bytes}")
    }
    // out: 0 stone 5
    // out: 2 stone 5
    find.finish()
}
```

A database keeps the last 32 statements it prepared, keyed by their SQL, as Python keeps its own, so `execute` and `query` with the same SQL again skip SQLite's parser and planner. `prepare` takes from the same cache, and `finish` gives a statement back to it. While a statement is out, the same SQL prepared again gets a statement of its own, so the same query can run inside its own loop. After `close`, a statement still out fails, and only needs its `finish`, and so does a `Backup`.

## How it's built

[std/sqlite.calx](../../std/sqlite.calx) calls a thin layer in C, [runtime/calx_sqlite.c](../../runtime/calx_sqlite.c), over SQLite's own C API. SQLite is its amalgamation, [runtime/sqlite/sqlite3.c](../../runtime/sqlite), unchanged. It's in the public domain, and its version, address and hash are in the [README](../../runtime/sqlite/README.md) beside it.

The compiler builds `sqlite3.c` once for each build mode, always optimized with `-O2`, and keeps the object in its cache. It's left out of ThinLTO, which would optimize it again in every release link, and linked only into programs that use `std.sqlite`. SQLite is built with the options its authors recommend for speed, such as no memory statistics, along with the full-text search (FTS5), R-tree and math functions Python's builds have. It runs in multi-thread mode, since a connection is only used by one thread at a time.

A value is read from a row in one call for a number, and in two for text or bytes: one for the length, then one that copies them into a list the right size. `query_records` [interns](../reference/strings.md#interned-strings) the columns' names, so the records share them.

## Speed

On our benchmark, an i9-13900K with a little other work running, each program on its performance cores, the best of 25 runs taken in turns, on a database in memory. The table has 200,000 rows of an integer key, a name from 1,000, an integer and a float. The comparisons are Python 3.14's `sqlite3`, which has SQLite 3.50.4, and Rust 1.91 with rusqlite 0.37, which builds its own SQLite 3.50.2, built for release with `x86-64-v3`:

| Work | Calx | Python | Rust `rusqlite` |
| --- | --- | --- | --- |
| `execute_many`, 200,000 rows | 41.3 ms | 93.1 ms | |
| `execute` 200,000 times, in a transaction | 49.2 ms | 211 ms | |
| A prepared statement, bound and run 200,000 times | 41.8 ms | | 64.6 ms |
| `query`, every row as values | 16.0 ms | 106 ms | 29.8 ms, or 24.0 ms as tuples |
| Stepping through a query's 95,000 rows, reading a number from each | 5.3 ms | 51.3 ms | 6.8 ms |
| `GROUP BY` the name, with a count, a sum and an average | 54.2 ms | 62.6 ms | 60.6 ms |

- Python's times are `executemany`, `execute` in a loop between `BEGIN` and `COMMIT`, `fetchall`, and a loop over the cursor.
- Rust's are `prepare_cached` and `execute` in a transaction, `query_map` into `Vec<Vec<Value>>` or into tuples of the columns' types, and `Rows::next`.
- The `GROUP BY` is SQLite's own work, and it's quicker here mostly for the newer SQLite and its options.
