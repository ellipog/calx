/* SQLite behind std.sqlite (CLX-108). SQLite itself is runtime/sqlite/sqlite3.c, its amalgamation
 * unchanged, which the compiler builds once on its own (toolchain.cpp). This file is the thin layer
 * std.sqlite calls, linked only into programs that use it.
 *
 * A connection is a `conn`, which std.sqlite holds as a number. It keeps the statements it has
 * prepared, up to CACHE of them, keyed by their SQL, as Python's sqlite3 keeps its own, so running
 * the same SQL again skips SQLite's parser and planner. A statement handed out is busy until it's
 * given back, reset and with its values cleared; the same SQL asked for while it's busy gets a
 * statement of its own, which is finalized when it's given back. Closing finalizes the idle
 * statements and closes SQLite's connection with sqlite3_close_v2, which keeps it for the
 * statements still out, and for the copies being made of it; the conn is freed when the last of
 * them comes back.
 *
 * A call that fails keeps SQLite's extended result code and a copy of its message in the conn, for
 * std.sqlite to copy out. Pointers std.sqlite gives for empty text or bytes may be null, which
 * SQLite would read as NULL, so those are bound as empty text and a zero-length blob. */
#include "calx_rt.h"
#include "sqlite/sqlite3.h"

#include <stdint.h>
#include <stdlib.h>
#include <string.h>

#define CACHE 32

typedef struct {
    sqlite3_stmt* stmt;
    char* sql; /* its SQL, the key, not NUL-terminated */
    size_t len;
    cx_u64 hash;
    cx_u64 used; /* when it was last handed out, to evict the least recently used */
    int busy;
    int tail_comment;
} entry;

/* Only refs and cancelled cross threads. The token has no pointer back to SQLite. */
typedef struct {
    int refs;
    int cancelled;
    cx_u64 remaining;
    cx_u64 started;
    cx_u64 timeout;
    cx_u64 cpu_started; /* by the clock of the thread that runs the connection */
    cx_u64 cpu;
    unsigned ticks;
} progress;

typedef struct {
    sqlite3* db;
    progress* limit;
    int restricted;
    enum { PRAGMA_NORMAL, PRAGMA_CHECK, PRAGMA_DEFERRED } pragma;
    int closed;
    int out;       /* statements handed out and not given back, and copies being made of it */
    int code;      /* the last error's extended result code, 0 if the last call didn't fail */
    char* message; /* and its message */
    cx_u64 clock;
    entry cache[CACHE];
} conn;

#define CONN(h) ((conn*)(intptr_t)(h))
#define STMT(h) ((sqlite3_stmt*)(intptr_t)(h))

void cx_sqlite_cancel(cx_i64 token) {
    progress* p = (progress*)(intptr_t)token;
    __atomic_store_n(&p->cancelled, 1, __ATOMIC_RELAXED);
}

void cx_sqlite_token_drop(cx_i64 token) {
    progress* p = (progress*)(intptr_t)token;
    if (p && __atomic_sub_fetch(&p->refs, 1, __ATOMIC_ACQ_REL) == 0) free(p);
}

static int stopped(progress* p) {
    if (__atomic_load_n(&p->cancelled, __ATOMIC_RELAXED)) return 1;
    if (!p->timeout && !p->cpu) return 0;
    cx_u64 passed = cx_clock_ns() - p->started;
    if (p->timeout && passed >= p->timeout) return 1;
    /* A thread can't have run for longer than has passed, so its clock, which is slower to read,
     * is left alone until then. */
    return p->cpu && passed >= p->cpu && cx_clock_thread_cpu_ns() - p->cpu_started >= p->cpu;
}

static int check_progress(void* data) {
    progress* p = data;
    if (p->remaining) {
        if (--p->remaining == 0) {
            __atomic_store_n(&p->cancelled, 1, __ATOMIC_RELAXED);
            return 1;
        }
        if (++p->ticks < 1000) return 0;
        p->ticks = 0;
    }
    return stopped(p);
}

void cx_sqlite_clear_progress(cx_i64 h) {
    conn* c = CONN(h);
    if (!c->limit) return;
    sqlite3_progress_handler(c->db, 0, NULL, NULL);
    cx_sqlite_token_drop((cx_i64)(intptr_t)c->limit);
    c->limit = NULL;
}

cx_i64 cx_sqlite_progress(cx_i64 h, cx_u64 instructions, cx_u32 timeout_ms, cx_u32 cpu_ms) {
    conn* c = CONN(h);
    progress* p = calloc(1, sizeof *p);
    if (!p) return 0;
    p->refs = 2; /* Connection and Calx token, released in either order. */
    p->remaining = instructions;
    p->timeout = (cx_u64)timeout_ms * 1000000;
    p->cpu = (cx_u64)cpu_ms * 1000000;
    if (p->cpu) p->cpu_started = cx_clock_thread_cpu_ns();
    if (p->timeout || p->cpu) p->started = cx_clock_ns();
    cx_sqlite_clear_progress(h);
    c->limit = p;
    /* Count even short statements in a script, not just multiples of the polling interval. */
    sqlite3_progress_handler(c->db, instructions ? 1 : 1000, check_progress, p);
    return (cx_i64)(intptr_t)p;
}

static void fail_with(conn* c, int code, const char* message) {
    if (code == SQLITE_INTERRUPT) cx_sqlite_clear_progress((cx_i64)(intptr_t)c);
    free(c->message);
    size_t n = strlen(message);
    c->message = (char*)malloc(n + 1);
    if (c->message) memcpy(c->message, message, n + 1);
    c->code = code ? code : SQLITE_ERROR;
}

static void fail_db(conn* c, int rc) {
    if (c->db) fail_with(c, sqlite3_extended_errcode(c->db), sqlite3_errmsg(c->db));
    else fail_with(c, rc, sqlite3_errstr(rc));
}

static void free_conn(conn* c) {
    free(c->message);
    free(c);
}

/* A NUL-terminated copy of `n` bytes, or null if there's no memory or they hold a NUL, which
 * would cut the text short where SQLite reads it. */
static char* terminated(conn* c, const cx_u8* p, size_t n, const char* what) {
    if (n && memchr(p, 0, n)) {
        fail_with(c, SQLITE_MISUSE, what);
        return NULL;
    }
    char* z = (char*)malloc(n + 1);
    if (!z) {
        fail_with(c, SQLITE_NOMEM, "out of memory");
        return NULL;
    }
    if (n) memcpy(z, p, n);
    z[n] = 0;
    return z;
}

static int authorize_sql(void* data, int action, const char* a, const char* b, const char* db, const char* source) {
    conn* c = data;
    (void)a;
    (void)b;
    (void)db;
    (void)source;
    if (!c->restricted) {
        /* Some pragmas take effect during prepare, before SQLite returns the tail. */
        if (action == SQLITE_PRAGMA && c->pragma != PRAGMA_NORMAL) {
            c->pragma = PRAGMA_DEFERRED;
            return SQLITE_IGNORE;
        }
        return SQLITE_OK;
    }
    switch (action) {
        case SQLITE_ATTACH: /* Includes SQLite's internal ATTACH for VACUUM and VACUUM INTO. */
        case SQLITE_DETACH:
        case SQLITE_PRAGMA:
        case SQLITE_CREATE_VTABLE:
        case SQLITE_DROP_VTABLE:
            return SQLITE_DENY;
        default:
            return SQLITE_OK;
    }
}

/* Opens the database at `path`, made if it isn't there unless `read_only`, as Python's
 * sqlite3.connect opens it, waiting up to 5 seconds for another connection's lock as its default
 * timeout does. A failed open gives a closed conn holding the error, which cx_sqlite_close frees;
 * 0 only if there's no memory for one. */
cx_i64 cx_sqlite_open(const cx_u8* path, cx_usize n, cx_bool read_only, cx_bool no_follow, cx_bool restricted) {
    conn* c = (conn*)calloc(1, sizeof(conn));
    if (!c) return 0;
    char* z = terminated(c, path, n, "the path has a NUL byte in it");
    if (!z) {
        c->closed = 1;
        return (cx_i64)(intptr_t)c;
    }
    int flags = read_only ? SQLITE_OPEN_READONLY : (SQLITE_OPEN_READWRITE | SQLITE_OPEN_CREATE);
    if (no_follow) {
#ifdef _WIN32
        /* The Windows VFS doesn't report SQLITE_OK_SYMLINK to SQLite's pager. */
        free(z);
        fail_with(c, SQLITE_CANTOPEN, "SQLite no-follow opens are unavailable on Windows");
        c->closed = 1;
        return (cx_i64)(intptr_t)c;
#else
        flags |= SQLITE_OPEN_NOFOLLOW;
#endif
    }
    int rc = sqlite3_open_v2(z, &c->db, flags, NULL);
    free(z);
    if (rc == SQLITE_OK && restricted) {
        rc = sqlite3_exec(c->db, "PRAGMA temp_store=MEMORY", NULL, NULL, NULL);
    }
    /* Replacing an authorizer on each strict prepare would expire cached statements. */
    c->restricted = restricted;
    if (rc == SQLITE_OK) rc = sqlite3_set_authorizer(c->db, authorize_sql, c);
    if (rc != SQLITE_OK) {
        fail_db(c, rc);
        sqlite3_close_v2(c->db);
        c->db = NULL;
        c->closed = 1;
        return (cx_i64)(intptr_t)c;
    }
    sqlite3_extended_result_codes(c->db, 1);
    sqlite3_busy_timeout(c->db, 5000);
    return (cx_i64)(intptr_t)c;
}

/* A checked-out statement keeps its owner, but must not re-enter the cache on release
 * after the connection's settings change. */
static void clear_cache(conn* c) {
    for (int i = 0; i < CACHE; i++) {
        entry* e = &c->cache[i];
        if (!e->stmt) continue;
        if (!e->busy) sqlite3_finalize(e->stmt);
        free(e->sql);
        memset(e, 0, sizeof *e);
    }
}

cx_i32 cx_sqlite_limit(cx_i64 h, cx_i32 category, cx_i32 value) {
    conn* c = CONN(h);
    int previous = sqlite3_limit(c->db, category, value);
    if (value >= 0 && value != previous) clear_cache(c);
    return previous;
}

cx_i32 cx_sqlite_busy_timeout(cx_i64 h, cx_i32 ms) {
    conn* c = CONN(h);
    int rc = sqlite3_busy_timeout(c->db, ms);
    /* PRAGMA busy_timeout captures the timeout at prepare time. */
    if (rc == SQLITE_OK) clear_cache(c);
    else fail_db(c, rc);
    return rc;
}

/* Finalizes the idle statements and closes the connection, rolling back a transaction left open.
 * The conn itself goes once no statement is out. */
cx_i32 cx_sqlite_close(cx_i64 h) {
    conn* c = CONN(h);
    int rc = SQLITE_OK;
    if (!c->closed) {
        cx_sqlite_clear_progress(h);
        clear_cache(c);
        rc = sqlite3_close_v2(c->db);
        c->closed = 1;
    }
    if (c->out == 0) free_conn(c);
    return rc;
}

cx_i32 cx_sqlite_error_code(cx_i64 h) { return CONN(h)->code; }

cx_usize cx_sqlite_error_len(cx_i64 h) {
    conn* c = CONN(h);
    return c->message ? strlen(c->message) : 0;
}

void cx_sqlite_error_copy(cx_i64 h, cx_u8* out) {
    conn* c = CONN(h);
    if (c->message) memcpy(out, c->message, strlen(c->message));
}

static int closed(conn* c) {
    if (!c->closed) return 0;
    fail_with(c, SQLITE_MISUSE, "the database is closed");
    return 1;
}

/* Also catch cancellation between prepare and step, or before a cache hit. */
static int interrupted(conn* c) {
    if (!c->limit || !stopped(c->limit)) return 0;
    fail_with(c, SQLITE_INTERRUPT, sqlite3_errstr(SQLITE_INTERRUPT));
    return 1;
}

static cx_u64 fnv(const cx_u8* p, size_t n) {
    cx_u64 h = 14695981039346656037ull;
    for (size_t i = 0; i < n; i++) h = (h ^ p[i]) * 1099511628211ull;
    return h;
}

/* Whether only white space and comments are between `s` and `end`, as SQLite reads them. */
static int only_space(const char* s, const char* end, int* comment) {
    while (s < end) {
        char ch = *s;
        if (ch == ' ' || ch == '\t' || ch == '\n' || ch == '\r' || ch == '\f') {
            s++;
        } else if (ch == '-' && s + 1 < end && s[1] == '-') {
            *comment = 1;
            while (s < end && *s != '\n') s++;
        } else if (ch == '/' && s + 1 < end && s[1] == '*') {
            *comment = 1;
            s += 2;
            while (end - s >= 2 && !(s[0] == '*' && s[1] == '/')) s++;
            s = end - s >= 2 ? s + 2 : end; /* a comment that isn't closed runs to the end */
        } else {
            return 0;
        }
    }
    return 1;
}

/* The statement `sql` holds, from the cache if it ran before and isn't busy. 0 with no error if
 * it holds only white space and comments, and 0 with one if it doesn't prepare or holds more than
 * one statement, as Python's execute refuses. */
cx_i64 cx_sqlite_prepare(cx_i64 h, const cx_u8* sql, cx_usize n, cx_bool strict) {
    conn* c = CONN(h);
    c->code = 0;
    if (closed(c) || interrupted(c)) return 0;
    if (n > 1000000000) {
        fail_with(c, SQLITE_TOOBIG, "the SQL is too long");
        return 0;
    }
    cx_u64 hash = fnv(sql, n);
    c->clock++;
    entry* spare = NULL; /* an empty slot, or else the idle one used longest ago */
    for (int i = 0; i < CACHE; i++) {
        entry* e = &c->cache[i];
        if (e->busy) continue;
        if (e->stmt && e->hash == hash && e->len == n && memcmp(e->sql, sql, n) == 0) {
            if (strict && e->tail_comment) {
                fail_with(c, SQLITE_MISUSE, "only whitespace may follow the statement");
                return 0;
            }
            e->busy = 1;
            e->used = c->clock;
            c->out++;
            return (cx_i64)(intptr_t)e->stmt;
        }
        if (!spare || (spare->stmt && (!e->stmt || e->used < spare->used))) spare = e;
    }
    sqlite3_stmt* st = NULL;
    const char* tail = NULL;
    if (strict) c->pragma = PRAGMA_CHECK;
    int rc = sqlite3_prepare_v3(c->db, (const char*)sql, (int)n, SQLITE_PREPARE_PERSISTENT, &st, &tail);
    int deferred = c->pragma == PRAGMA_DEFERRED;
    c->pragma = PRAGMA_NORMAL;
    if (rc != SQLITE_OK) {
        fail_db(c, rc);
        return 0;
    }
    if (!st) return 0;
    int tail_comment = 0;
    if (tail && !only_space(tail, (const char*)sql + n, &tail_comment)) {
        sqlite3_finalize(st);
        fail_with(c, SQLITE_MISUSE, "the SQL holds more than one statement; execute_script runs several");
        return 0;
    }
    if (strict && tail_comment) {
        sqlite3_finalize(st);
        fail_with(c, SQLITE_MISUSE, "only whitespace may follow the statement");
        return 0;
    }
    if (deferred) {
        sqlite3_finalize(st);
        if (interrupted(c)) return 0;
        rc = sqlite3_prepare_v3(c->db, (const char*)sql, (int)n, SQLITE_PREPARE_PERSISTENT, &st, NULL);
        if (rc != SQLITE_OK) {
            fail_db(c, rc);
            return 0;
        }
    }
    c->out++;
    if (spare) {
        char* key = (char*)malloc(n ? n : 1);
        if (key) {
            if (spare->stmt) {
                sqlite3_finalize(spare->stmt);
                free(spare->sql);
            }
            if (n) memcpy(key, sql, n);
            spare->stmt = st;
            spare->sql = key;
            spare->len = n;
            spare->hash = hash;
            spare->used = c->clock;
            spare->busy = 1;
            spare->tail_comment = tail_comment;
        }
    }
    return (cx_i64)(intptr_t)st;
}

/* Takes back a statement cx_sqlite_prepare gave: reset, its values cleared and idle in the cache,
 * or finalized if it isn't in it or the connection is closed. */
void cx_sqlite_release(cx_i64 h, cx_i64 s) {
    conn* c = CONN(h);
    sqlite3_stmt* st = STMT(s);
    c->out--;
    for (int i = 0; i < CACHE; i++) {
        entry* e = &c->cache[i];
        if (e->stmt != st) continue;
        sqlite3_reset(st);
        sqlite3_clear_bindings(st);
        e->busy = 0;
        return;
    }
    sqlite3_finalize(st);
    if (c->closed && c->out == 0) free_conn(c);
}

static cx_i32 bound(conn* c, int rc) {
    if (rc == SQLITE_OK) return 0;
    fail_db(c, rc);
    return rc;
}

cx_i32 cx_sqlite_bind_null(cx_i64 h, cx_i64 s, cx_i32 i) { return bound(CONN(h), sqlite3_bind_null(STMT(s), i)); }

cx_i32 cx_sqlite_bind_int(cx_i64 h, cx_i64 s, cx_i32 i, cx_i64 v) { return bound(CONN(h), sqlite3_bind_int64(STMT(s), i, v)); }

cx_i32 cx_sqlite_bind_real(cx_i64 h, cx_i64 s, cx_i32 i, cx_f64 v) { return bound(CONN(h), sqlite3_bind_double(STMT(s), i, v)); }

cx_i32 cx_sqlite_bind_text(cx_i64 h, cx_i64 s, cx_i32 i, const cx_u8* p, cx_usize n) {
    return bound(CONN(h), sqlite3_bind_text64(STMT(s), i, n ? (const char*)p : "", n, SQLITE_TRANSIENT, SQLITE_UTF8));
}

cx_i32 cx_sqlite_bind_blob(cx_i64 h, cx_i64 s, cx_i32 i, const cx_u8* p, cx_usize n) {
    if (n == 0) return bound(CONN(h), sqlite3_bind_zeroblob(STMT(s), i, 0));
    return bound(CONN(h), sqlite3_bind_blob64(STMT(s), i, p, n, SQLITE_TRANSIENT));
}

cx_bool cx_sqlite_read_only(cx_i64 s) { return sqlite3_stmt_readonly(STMT(s)) != 0; }

cx_i32 cx_sqlite_parameter_count(cx_i64 s) { return sqlite3_bind_parameter_count(STMT(s)); }

/* The index of the parameter written `name` in the SQL, such as `:id`, or 0 if there's none. */
cx_i32 cx_sqlite_parameter_index(cx_i64 s, const cx_u8* name, cx_usize n) {
    char small[128];
    char* z = n < sizeof small ? small : (char*)malloc(n + 1);
    if (!z || (n && memchr(name, 0, n))) {
        if (z != small) free(z);
        return 0;
    }
    if (n) memcpy(z, name, n);
    z[n] = 0;
    int i = sqlite3_bind_parameter_index(STMT(s), z);
    if (z != small) free(z);
    return i;
}

/* Runs the statement to its next row: 1 if there's one, 0 when it's done, -1 if it failed. Done,
 * it's reset, keeping its values, so it can be bound again, which SQLite refuses until it is. */
cx_i32 cx_sqlite_step(cx_i64 h, cx_i64 s) {
    conn* c = CONN(h);
    if (closed(c)) return -1;
    if (interrupted(c)) {
        sqlite3_reset(STMT(s));
        return -1;
    }
    int rc = sqlite3_step(STMT(s));
    if (rc == SQLITE_ROW) return 1;
    if (rc == SQLITE_DONE) {
        sqlite3_reset(STMT(s));
        return 0;
    }
    fail_db(c, rc);
    sqlite3_reset(STMT(s));
    return -1;
}

/* Runs the statement to its end, passing over any rows, then resets it, keeping its values. Gives
 * the rows an INSERT, UPDATE or DELETE changed, not counting triggers', 0 for any other statement,
 * or -1 if it failed. */
cx_i64 cx_sqlite_run(cx_i64 h, cx_i64 s) {
    conn* c = CONN(h);
    if (closed(c)) return -1;
    sqlite3_stmt* st = STMT(s);
    if (interrupted(c)) {
        sqlite3_reset(st);
        return -1;
    }
    sqlite3_int64 before = sqlite3_total_changes64(c->db);
    int rc;
    while ((rc = sqlite3_step(st)) == SQLITE_ROW) {
    }
    if (rc != SQLITE_DONE) {
        fail_db(c, rc);
        sqlite3_reset(st);
        return -1;
    }
    /* sqlite3_changes keeps the last INSERT, UPDATE or DELETE's count through other statements. */
    sqlite3_int64 n = sqlite3_total_changes64(c->db) == before ? 0 : sqlite3_changes64(c->db);
    sqlite3_reset(st);
    return n;
}

void cx_sqlite_reset(cx_i64 s) { sqlite3_reset(STMT(s)); }

void cx_sqlite_clear(cx_i64 s) { sqlite3_clear_bindings(STMT(s)); }

cx_i32 cx_sqlite_column_count(cx_i64 s) { return sqlite3_column_count(STMT(s)); }

/* SQLite's type for the column in the current row: 1 integer, 2 float, 3 text, 4 blob, 5 null. */
cx_i32 cx_sqlite_column_type(cx_i64 s, cx_i32 col) { return sqlite3_column_type(STMT(s), col); }

/* The hard heap limit in sqlite_column_bytes_oom.calx needs memory tracking before
 * SQLite starts. sqlite3_config is variadic, so call it from C. */
cx_i32 cx_sqlite_enable_memstatus(void) {
    return sqlite3_config(SQLITE_CONFIG_MEMSTATUS, 1);
}

/* Asking for the blob pointer first would expand a zeroblob just to measure it. */
cx_i32 cx_sqlite_column_bytes(cx_i64 h, cx_i64 s, cx_i32 col) {
    conn* c = CONN(h);
    if (closed(c)) return -1;
    int kind = sqlite3_column_type(STMT(s), col);
    if (kind != SQLITE_TEXT && kind != SQLITE_BLOB) return 0;
    sqlite3* db = c->db;
    /* Successful column reads leave a previous statement's error intact. An empty
     * script clears it without preparing anything or moving either cursor. */
    if (sqlite3_errcode(db) == SQLITE_NOMEM) {
        int rc = sqlite3_exec(db, "", NULL, NULL, NULL);
        if (rc != SQLITE_OK) {
            fail_db(c, rc);
            return -1;
        }
    }
    int n = sqlite3_column_bytes(STMT(s), col);
    /* A failed UTF-16 conversion also returns zero. Check before any other SQLite call. */
    if (n == 0 && sqlite3_errcode(db) == SQLITE_NOMEM) {
        fail_db(c, SQLITE_NOMEM);
        return -1;
    }
    return n;
}

cx_i64 cx_sqlite_column_int(cx_i64 s, cx_i32 col) { return sqlite3_column_int64(STMT(s), col); }

cx_f64 cx_sqlite_column_real(cx_i64 s, cx_i32 col) { return sqlite3_column_double(STMT(s), col); }

/* The column's value as UTF-8 text, converted as SQLite converts it: its length, then a copy. */
cx_usize cx_sqlite_column_text_len(cx_i64 s, cx_i32 col) {
    sqlite3_column_text(STMT(s), col);
    return (cx_usize)sqlite3_column_bytes(STMT(s), col);
}

void cx_sqlite_column_text_copy(cx_i64 s, cx_i32 col, cx_u8* out) {
    const unsigned char* p = sqlite3_column_text(STMT(s), col);
    int n = sqlite3_column_bytes(STMT(s), col);
    if (p && n > 0) memcpy(out, p, (size_t)n);
}

/* The column's value as bytes: its length, then a copy. */
cx_usize cx_sqlite_column_blob_len(cx_i64 s, cx_i32 col) {
    sqlite3_column_blob(STMT(s), col);
    return (cx_usize)sqlite3_column_bytes(STMT(s), col);
}

void cx_sqlite_column_blob_copy(cx_i64 s, cx_i32 col, cx_u8* out) {
    const void* p = sqlite3_column_blob(STMT(s), col);
    int n = sqlite3_column_bytes(STMT(s), col);
    if (p && n > 0) memcpy(out, p, (size_t)n);
}

/* The column's name, as the query names it: its length, then a copy. */
cx_usize cx_sqlite_column_name_len(cx_i64 s, cx_i32 col) {
    const char* p = sqlite3_column_name(STMT(s), col);
    return p ? strlen(p) : 0;
}

void cx_sqlite_column_name_copy(cx_i64 s, cx_i32 col, cx_u8* out) {
    const char* p = sqlite3_column_name(STMT(s), col);
    if (p) memcpy(out, p, strlen(p));
}

/* Runs every statement in `sql` in turn, as Python's executescript does. */
cx_i32 cx_sqlite_exec(cx_i64 h, const cx_u8* sql, cx_usize n) {
    conn* c = CONN(h);
    c->code = 0;
    if (closed(c)) return SQLITE_MISUSE;
    if (interrupted(c)) return SQLITE_INTERRUPT;
    char* z = terminated(c, sql, n, "the SQL has a NUL byte in it");
    if (!z) return c->code;
    int rc = SQLITE_OK;
    if (!c->limit) {
        rc = sqlite3_exec(c->db, z, NULL, NULL, NULL);
    } else {
        /* SQLite starts its progress counter over for each statement. A script of short
         * statements may never reach the callback, so check before preparing and running each. */
        const char* next = z;
        while (*next && !interrupted(c)) {
            sqlite3_stmt* st = NULL;
            rc = sqlite3_prepare_v2(c->db, next, -1, &st, &next);
            if (rc != SQLITE_OK) break;
            if (!st) continue; /* comments or empty statements */
            if (interrupted(c)) {
                sqlite3_finalize(st);
                break;
            }
            while (sqlite3_step(st) == SQLITE_ROW) {
            }
            rc = sqlite3_finalize(st); /* Also reports any error from step. */
            if (rc != SQLITE_OK) break;
        }
    }
    free(z);
    if (rc != SQLITE_OK) fail_db(c, rc);
    return c->code;
}

cx_i64 cx_sqlite_last_insert_id(cx_i64 h) { return sqlite3_last_insert_rowid(CONN(h)->db); }

cx_i32 cx_sqlite_autocommit(cx_i64 h) { return sqlite3_get_autocommit(CONN(h)->db); }

#define BACKUP(h) ((sqlite3_backup*)(intptr_t)(h))

/* Starts a copy of `h`'s database into `target`'s, or gives 0 with the error in `h`. The copy counts
 * as a statement handed out, so `h` stays till cx_sqlite_backup_finish. `target` must stay open. */
cx_i64 cx_sqlite_backup_start(cx_i64 h, cx_i64 target) {
    conn* c = CONN(h);
    conn* to = CONN(target);
    sqlite3_backup* b = sqlite3_backup_init(to->db, "main", c->db, "main");
    if (!b) {
        fail_with(c, sqlite3_extended_errcode(to->db), sqlite3_errmsg(to->db));
        return 0;
    }
    c->out++;
    return (cx_i64)(intptr_t)b;
}

/* Copies up to `pages` more pages, all that are left if it's negative: 1 if there are more, 0 when
 * the copy is whole, -1 if it failed. */
cx_i32 cx_sqlite_backup_step(cx_i64 h, cx_i64 b, cx_i32 pages) {
    conn* c = CONN(h);
    if (closed(c)) return -1;
    int rc = sqlite3_backup_step(BACKUP(b), pages);
    if (rc == SQLITE_OK) return 1;
    if (rc == SQLITE_DONE) return 0;
    /* SQLite sets no message on either connection before the copy is finished. */
    fail_with(c, rc, sqlite3_errstr(rc));
    return -1;
}

cx_i32 cx_sqlite_backup_pages(cx_i64 b) { return sqlite3_backup_pagecount(BACKUP(b)); }

cx_i32 cx_sqlite_backup_remaining(cx_i64 b) { return sqlite3_backup_remaining(BACKUP(b)); }

void cx_sqlite_backup_finish(cx_i64 h, cx_i64 b) {
    conn* c = CONN(h);
    sqlite3_backup_finish(BACKUP(b));
    c->out--;
    if (c->closed && c->out == 0) free_conn(c);
}

cx_usize cx_sqlite_version_len(void) { return strlen(sqlite3_libversion()); }

void cx_sqlite_version_copy(cx_u8* out) { memcpy(out, sqlite3_libversion(), strlen(sqlite3_libversion())); }
