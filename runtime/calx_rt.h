/* The Calx runtime, as generated code sees it.
 *
 * Every C file the compiler emits includes this header and nothing else, so it includes no
 * system headers: the types come from clang's predefined macros. The helpers here are the parts
 * of Java's semantics that C leaves undefined (CALX_SPEC.md, "Integer and float semantics"). */
#ifndef CALX_RT_H
#define CALX_RT_H

typedef __INT8_TYPE__ cx_i8;
typedef __INT16_TYPE__ cx_i16;
typedef __INT32_TYPE__ cx_i32;
typedef __INT64_TYPE__ cx_i64;
typedef __UINT8_TYPE__ cx_u8;
typedef __UINT16_TYPE__ cx_u16;
typedef __UINT32_TYPE__ cx_u32;
typedef __UINT64_TYPE__ cx_u64;
typedef __SIZE_TYPE__ cx_usize;
typedef __PTRDIFF_TYPE__ cx_isize;
typedef _Bool cx_bool;
typedef cx_u16 cx_char;
typedef cx_u32 cx_rune;
typedef float cx_f32;
typedef double cx_f64;

#ifdef __wasm__
#ifndef NULL
#define NULL ((void*)0)
#endif
typedef cx_usize size_t;
void* memcpy(void* dst, const void* src, cx_usize n);
void* memmove(void* dst, const void* src, cx_usize n);
void* memset(void* dst, int c, cx_usize n);
int memcmp(const void* a, const void* b, cx_usize n);
void* memchr(const void* s, int c, cx_usize n);
cx_usize strlen(const char* s);
#endif

typedef struct {
    const cx_u8* ptr;
    cx_usize len;
} cx_str;

/* The runtime's inline functions have no debug information of their own, so code inlined from
 * them takes the Calx line it was called from, which is what debuggers and stack traces show.
 * In debug builds, letting clang avoid always-inlining every helper cuts compile time ~15%
 * without losing line info. */
#ifdef CX_DEBUG
#define CX_INLINE static inline __attribute__((nodebug))
#else
#define CX_INLINE static inline __attribute__((always_inline, nodebug))
#endif
#define CX_LOOKUP static inline __attribute__((pure, nodebug))
#define CX_COLD __attribute__((cold, noreturn, noinline))

/* What a thread spinning on a lock or a flag runs between looks, so its core lets the other
 * thread on it run and draws less power: x86's pause; and isb on Arm, as Rust's spin_loop runs,
 * which waits about as long, where yield does nothing on most Arm cores (CLX-274). */
#if defined(__x86_64__) || defined(__i386__)
#define CX_SPIN_PAUSE() __builtin_ia32_pause()
#elif defined(__aarch64__)
#define CX_SPIN_PAUSE() __builtin_arm_isb(15)
#else
#define CX_SPIN_PAUSE() ((void)0)
#endif

/* iOS, on an iPhone or the simulator (CLX-408), which is Apple's, so __APPLE__ too, but whose SDK
 * leaves out what an app in its sandbox can't use, such as starting programs. clang names the
 * oldest iOS a build is for, which no other target has. */
#if defined(__APPLE__) && defined(__ENVIRONMENT_IPHONE_OS_VERSION_MIN_REQUIRED__)
#define CX_IOS 1
#endif

/* The runtime's functions (D123). In a program each is a function. In a library, built with
 * `calx build --lib`, each is a pointer to the program's own, filled in when the program opens
 * the library, so the two share one allocator, one output and one way to panic. The compiler
 * reads the list from here: every function declared with `CX_FN`, in order. */
/* A C function's name as the linker sees it, for `extern "C"` declarations: an asm label gives
 * it, so the name Calx calls it by can't meet one a header declares. */
#define CX_SYMBOL_2(prefix, name) #prefix name
#define CX_SYMBOL_1(prefix, name) CX_SYMBOL_2(prefix, name)
#define CX_SYMBOL(name) CX_SYMBOL_1(__USER_LABEL_PREFIX__, name)
#ifdef CX_LIBRARY
#define CX_FN(ret, name, params) extern ret(*name) params
#elif defined(__APPLE__)
/* On macOS each has the asm label std's `extern "C"` declarations give it too. Mach-O's names
 * start with '_', so clang keeps a labelled name apart from a plain one, and ThinLTO took std's
 * call by its label and the runtime's definition for two functions, and dropped the definition
 * as one nothing calls (CLX-279). */
#define CX_FN(ret, name, params) ret name params __asm__(CX_SYMBOL(#name))
#else
#define CX_FN(ret, name, params) ret name params
#endif

/* Each function starts with this for every view parameter: a view points at a whole, live,
 * aligned value for the whole call, since views can't be stored or outlive what they view (D48).
 * Saying so lets clang read a view's fields once before a loop instead of on every pass, even
 * after the function is inlined, which a parameter attribute wouldn't survive. */
#if __has_builtin(__builtin_assume_dereferenceable)
#define CX_VIEW(p) (__builtin_assume_dereferenceable((p), sizeof(*(p))), \
                    (void)__builtin_assume_aligned((p), _Alignof(__typeof__(*(p)))))
#else
#define CX_VIEW(p) ((void)__builtin_assume_aligned((p), _Alignof(__typeof__(*(p)))))
#endif

/* The pointer `p`, to a `T` that may also be read or written as another type, which `cast` in
 * `unsafe` code gives a way to do. */
#define CX_ANY(T, p) (__extension__({ typedef T __attribute__((__may_alias__)) cx_any; (cx_any*)(p); }))

/* `String`: UTF-8 bytes. With `cap` 0 it doesn't own them: an empty string, or a string literal,
 * which costs nothing to make. Changing such a string copies it to the heap first. All zero bits
 * is the empty string, so a value that was moved away can be zeroed and dropped again safely. */
typedef struct {
    cx_u8* ptr;
    cx_usize len;
    cx_usize cap;
} cx_String;

/* Startup and exit, called by the generated `main`. */
CX_FN(void, cx_start, (int argc, char** argv));
CX_FN(int, cx_finish, (void));
/* The status a `main` that failed ends with, 1, for what runs as the program ends (std.signal). */
CX_FN(void, cx_exit_status, (int code));
/* A test program's start, for `calx test`: `cx_start`, then the test it's asked to run, -1 to
 * list tests, or -2 when running as a persistent batched worker. */
CX_FN(cx_i64, cx_test_start, (int argc, char** argv));
CX_FN(cx_i64, cx_test_worker_next, (void));
CX_FN(int, cx_test_worker_done, (int status));
CX_FN(void, cx_test_dirty, (void));
CX_FN(void, cx_test_named, (cx_str name));
/* The test that's running and which of its checks this is, for std.check. */
CX_FN(const cx_u8*, cx_test_name, (void));
CX_FN(cx_usize, cx_test_name_len, (void));
CX_FN(cx_u64, cx_test_part, (void));
/* What every `@export_c` function starts with: a check that the runtime is running, which ends
 * the process, saying so, when it isn't (CLX-333). And what a program whose functions C can call
 * does as it starts, since C can call them on threads of its own. */
CX_FN(void, cx_export_enter, (const char* name));
CX_FN(int, cx_callback_enter, (cx_bool host));
CX_FN(void, cx_callback_leave, (int activation));
CX_FN(void, cx_foreign_threads, (void));
#ifdef CX_STATICLIB
/* In a static library, what each `@export_c` function calls its Calx function through instead:
 * `run(args)`, with a panic in it caught and given to the host, rather than ending its process.
 * 1 if `run` returned, and 0 if it panicked, or if an earlier panic has stopped the library, when
 * `run` isn't called at all (CLX-407). */
int cx_staticlib_call(const char* name, void (*run)(void*), void* args);
/* What the compiler's `__cx_load.c` gives every C-ABI library: the thunk that runs its `@on_load`
 * function, which the runtime calls as the system loads the library, and that function's name, or
 * null and "" for a library without one (CLX-736). */
extern void (*const cx_on_load)(void*);
extern const char cx_on_load_name[];
#endif
/* An `@export_c` function's C name is for the linker to find, outside a static library too: a
 * DLL's or a shared library's export when it's built as one (CX_CDYLIB), and otherwise just
 * visible where everything else is hidden. */
#if defined(_WIN32) && defined(CX_CDYLIB)
#define CX_EXPORT_C __declspec(dllexport)
#else
#define CX_EXPORT_C __attribute__((visibility("default")))
#endif
/* A thread's variable of the runtime's, where it's only declared. `-fvisibility=hidden` is about
 * definitions, so without this clang takes such a variable to be another library's, and on x86-64
 * Linux code in a shared library calls `__tls_get_addr` for each one it uses. Hidden, they're this
 * library's own, and one call in a function does for all of them. */
#define CX_THREAD_LOCAL __attribute__((visibility("hidden"))) _Thread_local

/* The command line, in UTF-8, behind std.env. */
CX_FN(cx_usize, cx_arg_count, (void));
CX_FN(const cx_u8*, cx_arg, (cx_usize i));
CX_FN(cx_usize, cx_arg_len, (cx_usize i));
CX_FN(cx_i64, cx_env_get, (const cx_u8* name, cx_usize n, cx_u8* out, cx_usize cap));
CX_FN(cx_u32, cx_env_os, (void));
CX_FN(cx_u32, cx_env_arch, (void));
CX_FN(cx_u32, cx_env_native_arch, (void));
CX_FN(cx_u32, cx_env_elevated, (void));
CX_FN(cx_i64, cx_env_user_id, (void));
CX_FN(cx_i64, cx_env_user_name, (cx_u8* out, cx_usize cap));
CX_FN(const cx_u8*, cx_script, (void));
CX_FN(cx_usize, cx_script_len, (void));

/* Nanoseconds from a clock that only goes forward, behind std.time (D88). */
CX_FN(cx_u64, cx_clock_ns, (void));
/* The CPU time the calling thread has used, in nanoseconds, behind std.time's `ThreadClock`. */
CX_FN(cx_u64, cx_clock_thread_cpu_ns, (void));
/* The wall clock, in milliseconds since 1970 in UTC, and the local time zone's offset from UTC
 * at a moment, in seconds, behind std.time's `Timestamp`. */
CX_FN(cx_i64, cx_clock_unix_ms, (void));
CX_FN(cx_i32, cx_clock_local_offset, (cx_i64 unix_ms));
/* The local time zone's abbreviation at a moment, such as `CET`, written to `out` if it fits in
 * `cap` bytes: its length, more than `cap` if it didn't fit, or -1 where there's none, as on
 * Windows. */
CX_FN(cx_i64, cx_clock_zone_abbreviation, (cx_i64 unix_ms, cx_u8* out, cx_usize cap));

/* Output. Standard output is buffered, and flushed at exit and before a panic. */
CX_FN(void, cx_print_str, (cx_str s));
CX_FN(void, cx_print_i64, (cx_i64 v));
CX_FN(void, cx_print_u64, (cx_u64 v));
CX_FN(void, cx_print_f64, (cx_f64 v));
CX_FN(void, cx_print_f32, (cx_f32 v));
CX_FN(void, cx_print_bool, (cx_bool v));
CX_FN(void, cx_print_char, (cx_char v));
CX_FN(void, cx_print_rune, (cx_rune v));
CX_FN(void, cx_print_newline, (void));
/* Bytes to and from the standard streams, behind std.io. `cx_in_read` gives how many it read,
 * and 0 at the end. */
CX_FN(cx_usize, cx_in_read, (cx_u8* p, cx_usize n));
CX_FN(void, cx_out_write, (const cx_u8* p, cx_usize n));
CX_FN(void, cx_out_flush, (void));
/* For std.io's `Stdout` and `reader_gone`: a flush that gives 0, -1 once standard output's reader
 * has gone, or errno, and whether it has gone, after which what's written there is dropped. */
CX_FN(cx_i32, cx_out_flush_checked, (void));
CX_FN(cx_u32, cx_out_gone, (void));

/* `eprint` and `eprintln`: between these, the print functions write to standard error, which
 * isn't buffered. Output waiting for standard output goes first, so the two keep their order.
 * Afterwards they write where they were writing, which matters inside a `show` written by hand
 * (D102): one that calls `eprint` while its value goes into a string. */
typedef struct {
    void* fmt;
    int err;
} cx_out_to;
CX_FN(cx_out_to, cx_err_begin, (void));
CX_FN(void, cx_err_end, (cx_out_to was));

/* A panic: `cx_panic_begin` starts the message on standard error, the print functions add to
 * it, and `cx_panic_end` finishes it, writes the stack trace and exits with status 101. */
__attribute__((cold, noinline)) CX_FN(void, cx_panic_begin, (const char* at));
CX_COLD CX_FN(void, cx_panic_end, (void));
/* std.panic's `isolate` (CLX-535): runs `run(arg)`, and comes back here if it panics: 1 if it
 * returned, and 0 if it panicked, when the panic's text is kept for `cx_panic_caught` and what the
 * call made is left where it is, never freed. */
CX_FN(cx_bool, cx_isolate, (void (*run)(void*), void* arg));
/* The panic `cx_isolate` last caught on this thread, as std.panic's hook is given one: its message
 * (0), its place (1), its trace (2) and its thread's name (3), as UTF-8, and each one's length, until
 * `cx_panic_caught_done` lets it go. Its context is `cx_panic_context_count(2)` and the rest. */
CX_FN(const cx_u8*, cx_panic_caught, (cx_u32 part));
CX_FN(cx_usize, cx_panic_caught_len, (cx_u32 part));
CX_FN(cx_u64, cx_panic_caught_trace, (void));
CX_FN(void, cx_panic_caught_done, (void));
CX_FN(const cx_String*, cx_panic_trace_read, (const cx_String* trace, cx_u64 raw));
CX_FN(cx_String*, cx_panic_trace_mut, (cx_String* trace, cx_u64* raw));
CX_FN(cx_u64, cx_panic_trace_retain, (cx_u64 raw));
CX_FN(void, cx_panic_trace_release, (cx_u64 raw));
CX_FN(cx_u64, cx_trace_symbolize_count, (void));
void cx_panic_trace_before_unload(void* handle);
void cx_panic_trace_purge_heap(void* heap);
/* How many of the runtime's locks this thread holds: `isolate` can't catch a panic then, since the
 * lock would stay held, so the panic ends the program (CLX-535). Called in the runtime only. */
extern CX_THREAD_LOCAL int cx_crit_depth;
#define CX_CRIT_ENTER() ((void)cx_crit_depth++)
#define CX_CRIT_LEAVE() ((void)cx_crit_depth--)
/* Out of memory with one of those locks held, which ends the program even inside `isolate`. The
 * runtime calls it, and so does tests/std/panic_isolate_lock.calx, through `extern "C"`, so it's a
 * `CX_FN`: on macOS that gives it the label Calx's call has, without which ThinLTO dropped its
 * definition and the test didn't link (CLX-279, CLX-539). */
CX_COLD CX_FN(void, cx_panic_capacity_held, (void));
/* Plugin heaps (CLX-74), which std.plugin wraps, and which a host that isn't Calx can call as they
 * are. `cx_plugin_heap_new` makes a heap that holds up to `limit` bytes, 0 for the
 * most a heap can, and gives 0 when no more can be made. `cx_plugin_call` runs `run(arg)` with
 * every allocation on this thread taken from `heap`, under a catch, as `cx_isolate` does, with
 * `fuel` ticks to run in, or no limit for a negative `fuel` (CLX-6): 1 if it returned, and 0 if it
 * panicked or ran out of fuel, when the panic is kept for `cx_panic_caught` and the heap has been
 * reset, so nothing the call made is left. `cx_plugin_heap_reset` forgets every block of a heap,
 * and `cx_plugin_heap_free` gives the whole heap back. `cx_plugin_heap_info` gives its bytes in
 * use (0), its blocks in use (1), its bytes committed (2), the most bytes in use at once (3), and
 * its limit (4); `cx_plugin_memory` the bytes every heap has committed (0) and how many heaps
 * there are (1). */
CX_FN(cx_u64, cx_plugin_heap_new, (cx_usize limit));
CX_FN(void, cx_plugin_heap_reset, (cx_u64 heap));
CX_FN(void, cx_plugin_heap_free, (cx_u64 heap));
CX_FN(cx_usize, cx_plugin_heap_info, (cx_u64 heap, cx_u32 what));
CX_FN(cx_usize, cx_plugin_memory, (cx_u32 what));
CX_FN(cx_bool, cx_plugin_call, (cx_u64 heap, cx_i64 fuel, void (*run)(void*), void* arg));
CX_FN(cx_bool, cx_plugin_call_out, (cx_u64 heap, cx_i64 fuel, void (*run)(void*), void (*copy)(void*), void* arg, cx_bool reset));
/* As call_out with reset, borrowing 260 words (4 presence masks and 256 handles). During load
 * the caller supplies fresh, zeroed, writable storage. Subsequent calls only read it. */
CX_FN(cx_bool, cx_plugin_call_slots, (cx_u64 heap, cx_i64 fuel, void (*run)(void*), void (*copy)(void*), void* arg,
                                     const cx_i64* words, cx_bool loading));
CX_FN(cx_i64, cx_registration, (cx_u32 op, cx_u32 index, cx_i64 value));
/* Tick budgets (CLX-6). A build with `--fuel` counts a tick at each pass of a loop and each call
 * of a function, from this thread's `cx_fuel`, and panics at `<budget>` when it runs out, which a
 * plugin's call catches. `cx_fuel_set` gives this thread `fuel` ticks, or no limit for a negative
 * `fuel`, the default; `cx_fuel_left` gives what's left, or -1 for no limit. A build without
 * `--fuel` counts nothing. */
CX_FN(void, cx_fuel_set, (cx_i64 fuel));
CX_FN(cx_i64, cx_fuel_left, (void));
__attribute__((cold, noinline)) CX_FN(void, cx_fuel_out, (void));
/* Plugin libraries bound to this program (CLX-623). A library `calx build --plugin` built has a
 * runtime of its own; `cx_plugin_bind` gives it this one's, through the `bind` of the descriptor
 * its `calx_plugin_info` gave, so its calls count their ticks from this thread's fuel, check its
 * stack floor, allocate in its plugin heap and give their panics to its catch (calx_rt.c, "plugins
 * bound to their host"). 0 when it's bound; 1 for a descriptor whose version this runtime can't
 * read; 2 for a plugin built without `bind`; 3 when the plugin refused, as one already started;
 * 4 when the plugin can't use this runtime's host table. */
CX_FN(cx_i32, cx_plugin_bind, (const void* descriptor));
CX_FN(const cx_u32*, cx_plugin_set_interrupt, (const cx_u32* flag));
#ifdef CX_PLUGIN
/* In a plugin library (CLX-623): its `cx_ph_cur` while a call of its host's runs it inside one of
 * the host's plugin heaps. cx_alloc then takes from the host's allocator, through `cx_host_alloc`,
 * and cx_free and cx_realloc give a block in the host's heaps, `cx_host_lo` and the `cx_host_span`
 * bytes after it, back there. A block the heap can't give panics as one full at `cx_host_limit`
 * bytes. Called in the runtime only. */
#define CX_PH_HOST ((void*)1)
/* A bound call that hasn't made a heap yet. Zero means no bound call. */
#define CX_PH_OWNER_PENDING ((cx_u64)-1)
extern void* (*cx_host_alloc)(cx_usize n);
extern void (*cx_host_free)(void* p, cx_usize n);
extern void* (*cx_host_realloc)(void* p, cx_usize old, cx_usize n, cx_usize keep);
extern __UINTPTR_TYPE__ cx_host_lo;
extern cx_usize cx_host_span;
extern CX_THREAD_LOCAL cx_usize cx_host_limit;
#endif
/* A function built with `--plugin-stack` or `--fuel` checks the stack as it starts: inside a plugin's call,
 * `cx_stack_floor` is 512 KiB above the end of the thread's stack, and a call below it panics at
 * `<stack>`, in Calx code, so the runtime's C a plugin calls always has room, and a plugin's
 * recursion is caught wherever it would have overflowed. Outside a call it's 0. */
CX_COLD CX_FN(void, cx_stack_out, (void));
#define CX_FUEL_NONE ((cx_i64)0x7FFFFFFFFFFFFFFF)
#ifndef CX_LIBRARY
extern CX_THREAD_LOCAL cx_i64 cx_fuel;
void cx_fuel_disarm(void);
void cx_fuel_restore(void);
#define CX_FUEL_TICK() (__builtin_expect(--cx_fuel < 0, 0) ? cx_fuel_out() : (void)0)
/* `n` ticks at once, for a loop whose turns are known as it starts: out of fuel exactly when `n`
 * ticks one by one would be. `cx_fuel` is never below 0 outside `cx_fuel_out`. */
#define CX_FUEL_CHARGE(n) \
    (__builtin_expect((cx_u64)(n) > (cx_u64)cx_fuel, 0) ? cx_fuel_out() : (void)(cx_fuel -= (cx_i64)(n)))
extern CX_THREAD_LOCAL cx_usize cx_stack_floor;
#define CX_STACK_ENTER() \
    (__builtin_expect((cx_usize)__builtin_frame_address(0) < cx_stack_floor, 0) ? cx_stack_out() : (void)0)
#define CX_FUEL_ENTER() (CX_FUEL_TICK(), CX_STACK_ENTER())
/* A plugin library built with `--plugin-interrupt` also looks at its host's flag, once in
 * `CX_POLL_TICKS` ticks, which is well under a microsecond of ordinary code, so that a tick costs it what it costs
 * any plugin. `cx_plugin_poll_at` is what `cx_fuel` is at the last tick before the next look, never
 * below 0, so one comparison finds both a look that's due and fuel that's gone. The looks are so many
 * ticks from the call's start, whatever its budget, so a replay stops at the same one. */
#define CX_POLL_TICKS 256
extern CX_THREAD_LOCAL cx_i64 cx_plugin_poll_at;
__attribute__((cold, noinline)) void cx_plugin_ticked(void);
__attribute__((cold, noinline)) void cx_plugin_charged(cx_u64 n);
__attribute__((cold, noinline)) void cx_plugin_poll(void);
#define CX_PLUGIN_TICK() (__builtin_expect(--cx_fuel < cx_plugin_poll_at, 0) ? cx_plugin_ticked() : (void)0)
#define CX_PLUGIN_ENTER() (CX_PLUGIN_TICK(), CX_STACK_ENTER())
/* `n` ticks at once. The turns they pay for tick no more, so the loop calls `cx_plugin_poll` between
 * each `CX_POLL_TICKS` of them. */
#define CX_PLUGIN_CHARGE(n) \
    (__builtin_expect((cx_u64)(n) > (cx_u64)cx_fuel || cx_fuel - (cx_i64)(n) < cx_plugin_poll_at, 0) \
         ? cx_plugin_charged((cx_u64)(n)) \
         : (void)(cx_fuel -= (cx_i64)(n)))
#endif
/* A `@track_caller` function's hidden parameter as a `str`: the place that called it, a zero byte,
 * and the name of the function that call is in, which std.core's `caller_from` takes apart for
 * `caller()` (CLX-175). Panics print only the place, up to the zero. */
CX_INLINE cx_str cx_caller_str(const char* at) {
    cx_usize n = __builtin_strlen(at);
    return (cx_str){(const cx_u8*)at, n + 1 + __builtin_strlen(at + n + 1)};
}
/* Writes Calx frames of the calling thread's stack through `text`, a line each, in calx_trace.c:
 * all of them (`mode` 0), or for a panic in a `parallel for`, the part of them this thread has
 * (1 to 3, which `cx_trace_write` explains). */
__attribute__((cold, noinline)) CX_FN(void, cx_trace_write, (void (*text)(const char*), int mode, int ending));
__attribute__((cold, noinline)) int cx_trace_capture(void** frames, int cap);
__attribute__((cold, noinline)) void cx_trace_write_frames(void (*text)(const char*), void* const* frames, int n, int mode,
                                                           int ending);
int cx_trace_module_has_frames(void* handle, void* const* frames, int n);
void cx_trace_after_unload(void* handle);
/* Writes the Calx frames of a stack taken earlier, `n` return addresses with the innermost first,
 * as `cx_trace_write` writes a thread's own. Called in the runtime only. */
__attribute__((cold, noinline)) void cx_trace_frames(void (*text)(const char*), void* const* frames, int n);
/* Names the `n` stacks std.stacks took, `counts[i]` return addresses each, one stack after another in
 * `frames` and each the innermost first, with C's functions and libraries' too, and gives each
 * stack's lines to `text`. The files are read once for them all. Called in the runtime only. */
__attribute__((cold, noinline)) void cx_trace_stacks(void (*text)(void* to, cx_usize stack, const char* line), void* to,
                                                     void* const* frames, const cx_u32* counts, cx_usize n);
/* Where the call that returns to `at` is, as `game+0x12f0`: the file it's in and how far from where
 * the system loaded that. Called in the runtime only. */
__attribute__((cold, noinline)) void cx_trace_place(void* at, char* out, cx_usize cap);
/* Whether the instruction at `pc` is in code compiled from Calx, by its line (CLX-535). Called in
 * the runtime only. */
__attribute__((cold, noinline)) int cx_trace_calx_pc(__UINTPTR_TYPE__ pc);
/* Whether it's in one of the runtime's inline functions, which a debug build doesn't inline
 * (CLX-760). Called in the runtime only. */
__attribute__((cold, noinline)) int cx_trace_inline_pc(__UINTPTR_TYPE__ pc);
/* A thread's context (std.panic), as it's kept for a panic or by a look at the thread: its frames,
 * the innermost first, and how many more there were (calx_rt.c). Used in the runtime only. */
typedef struct {
    cx_u32 len, values;
    cx_u8 text[64];
    cx_i64 value[4];
} cx_ctx_frame;
typedef struct {
    cx_u32 n, more;
    cx_ctx_frame f[32];
} cx_ctx_list;
#define CX_NAME_CAP 32
/* The program's threads, for std.stacks (CLX-850): the main thread, and each the runtime started
 * with `cx_os_thread`, has a record in a list from its start to its end. A thread takes the list's
 * lock to join it and to leave it, so while a look holds the lock, no thread in the list has ended.
 * Used in the runtime only. */
typedef struct cx_thread_rec {
    struct cx_thread_rec* prev;
    struct cx_thread_rec* next;
    cx_u64 id;                  /* the system's number for it */
    void* os;                   /* a handle to it on Windows, its pthread_t on macOS */
    const char* name;           /* its name, CX_NAME_CAP bytes in its own memory */
    const void* context;        /* its context, in its own memory */
    __UINTPTR_TYPE__ low, high; /* its stack */
    struct cx_look* look;       /* what the last look found, once there has been one (calx_stacks.c) */
    int hidden;                 /* the runtime's own thread that ends the program, which isn't shown */
} cx_thread_rec;
int cx_threads_lock(cx_u64 within_ns);
void cx_threads_unlock(void);
cx_thread_rec* cx_threads_first(void);
cx_thread_rec* cx_thread_mine(void);
void cx_thread_context(const cx_thread_rec* t, int owners, cx_ctx_list* out);
void cx_ctx_lines(void (*text)(const char*), const cx_ctx_list* l);
/* Called before the program ends itself. On Windows a look stops one thread at a time, and ending the
 * process first ends every other thread: the one that looks could end between stopping this one and
 * letting it go, and the program would never end. So this waits for that, and no look stops one after. */
void cx_looks_end(void);
extern int cx_looks_over;
/* As the program ends without taking its locks: writes what standard output has waiting, if it can. */
void cx_out_give_up(void);
#ifndef __APPLE__
/* Set while this thread reads another's stack, or its own from a signal handler: a bad memory access,
 * or a wrong signature (`CX_WALK_ILL`), then goes back there, a `sigjmp_buf` on Linux and a `CONTEXT`
 * on Windows, and ends the reading. */
extern CX_THREAD_LOCAL void* cx_fault_to;
/* On 64-bit Arm a return address can be signed. The unwinder checks the signature where the tables say
 * there is one, and a wrong one is an illegal instruction on newer processors. A thread stopped in the
 * dynamic linker, as it looks up a function, can lead the unwinder to that. */
#if defined(__linux__) && defined(__aarch64__)
#define CX_WALK_ILL
#endif
#endif
#ifndef _WIN32
/* The instruction a signal stopped, from the context its handler is given, or 0. */
__UINTPTR_TYPE__ cx_signal_pc(void* context);
#endif
#if defined(_WIN32) || (defined(__APPLE__) && defined(__aarch64__))
/* Whether `pc` is inside the compiler's stack-probe helper (`__chkstk` / `___chkstk_darwin`),
 * called from a function's prologue when its frame is bigger than a page. Called in the runtime
 * only. */
__attribute__((cold, noinline)) int cx_trace_is_chkstk(__UINTPTR_TYPE__ pc);
#endif
#ifdef _WIN32
/* Up to `max` return addresses of the calling thread's stack into `frames`, the innermost first,
 * from its caller's caller on after skipping `skip`: Windows' RtlCaptureStackBackTrace, or on Arm64
 * a walk of its own (calx_rt.c). Gives how many. Called in the runtime only. */
int cx_stack_capture(void** frames, int max, int skip);
#endif
#if defined(__aarch64__) || defined(_M_ARM64)
/* Arm64's optional instructions that the runtime has paths for (CLX-281), as x86's are asked of
 * cpuid: CRC32, AES with PMULL, SHA-1 and SHA-256, and SHA-512. Asked of the system once. Called in
 * the runtime only. */
enum { CX_ARM_CRC32 = 1, CX_ARM_AES = 2, CX_ARM_SHA2 = 4, CX_ARM_SHA512 = 8 };
cx_u32 cx_arm_features(void);
#endif
CX_COLD CX_FN(void, cx_panic_index, (cx_usize index, cx_usize length, const char* at));
CX_COLD CX_FN(void, cx_panic_div_zero, (const char* at));
CX_COLD CX_FN(void, cx_panic_unwrap, (const char* at));
CX_COLD CX_FN(void, cx_panic_unwrap_err, (const char* at));
CX_COLD CX_FN(void, cx_panic_insert, (cx_usize index, cx_usize length, const char* at));
CX_COLD CX_FN(void, cx_panic_set_len, (cx_usize length, cx_usize capacity, const char* at));

/* `parallel for`: calls `body(ctx, begin, end)` for chunks covering 0..n, on the worker threads
 * and this one, and returns once every iteration has run. Inside another `parallel for`, its
 * chunks go to the threads that are free, or all run on this one if none can take them. */
CX_FN(void, cx_parallel, (cx_u64 n, void (*body)(void* ctx, cx_u64 begin, cx_u64 end), void* ctx));
/* `parallel(pool) for` (CLX-71): as `cx_parallel`, on a pool std.pool's `Pool.new` made, whose
 * `par_pool*` is `pool`. One thread at a time runs a loop on it; another waits. */
CX_FN(void, cx_parallel_on, (cx_u64 pool, cx_u64 n, void (*body)(void* ctx, cx_u64 begin, cx_u64 end), void* ctx));
/* How many threads `parallel for` uses, and pools of the program's, behind std.pool. */
CX_FN(void, cx_set_workers, (cx_usize n));
CX_FN(cx_usize, cx_workers, (void));
CX_FN(cx_u64, cx_pool_new, (cx_usize threads));
CX_FN(void, cx_pool_close, (cx_u64 pool));

/* Memory, in calx_alloc.c (D95). A block is freed, or reallocated, with the size it was last
 * given, which the compiler always knows, so blocks have no header. Freeing a null pointer does
 * nothing. Running out panics, so `cx_alloc` never gives null: with that, clang has a function's
 * result written straight into the block, as in `Box(f())`, not on the stack and then copied. */
__attribute__((malloc, alloc_size(1), returns_nonnull)) CX_FN(void*, cx_alloc, (cx_usize size));
CX_FN(void*, cx_realloc, (void* p, cx_usize old, cx_usize size));
CX_FN(void, cx_free, (void* p, cx_usize size));
/* As cx_realloc, but only the first `keep` bytes need to come with it, for a list's growing: what
 * it holds, not its room to spare. Called in the runtime only. */
void* cx_realloc_keep(void* p, cx_usize old, cx_usize size, cx_usize keep);
/* How many blocks are allocated, in debug builds; 0 in others. */
CX_FN(cx_usize, cx_alloc_live, (void));
/* For a debug build that ends with blocks allocated: with `CALX_LEAKS=1` in the environment when
 * the program started, writes each one's size and where it was allocated to standard error, and
 * returns 1; otherwise returns 0. Called in the runtime only. */
int cx_alloc_report(void);
/* What this thread's done so far, for std.probe: six counts, in the order of its `Counts`. Only in a
 * runtime built with CX_PROBE, which a program that calls this gets (calx_probe.h). */
void cx_probe_read(cx_u64* out) __asm__(CX_SYMBOL("cx_probe_read"));
/* Gives the system back the memory of freed blocks that it can, and returns how many bytes. */
CX_FN(cx_usize, cx_alloc_trim, (void));
/* Makes room for `extra` more elements of `size` bytes in a list's buffer of `*cap`, holding
 * `len`, growing it to at least twice its size. Returns the buffer, which may have moved. Only
 * the check for room is inline. The growing is a cold call, out of line so a loop that pushes
 * keeps its registers for the loop, and it's given a copy of the capacity, not the list's own: a
 * call given the address of a field of a list in a local kept the list in memory, where a store
 * to an element might change it, so its pointer, length and capacity were read back after each
 * one (D158). A length is never past its capacity, so `*cap - len` doesn't wrap. */
__attribute__((cold, noinline)) CX_FN(void*, cx_grow_to, (void* ptr, cx_usize* cap, cx_usize len, cx_usize extra, cx_usize size));
CX_COLD CX_FN(void, cx_panic_capacity, (void));
CX_INLINE void* cx_grow(void* ptr, cx_usize* cap, cx_usize len, cx_usize extra, cx_usize size) {
    if (__builtin_expect(extra <= *cap - len, 1)) return ptr;
    cx_usize c = *cap;
    ptr = cx_grow_to(ptr, &c, len, extra, size);
    *cap = c;
    return ptr;
}
/* Room for `extra` more in a deque's ring, which runs from `*head` round its buffer: grown as a
 * list's is, then with the run that wrapped moved so the ring is whole again (D110). The growing
 * is out of line and given copies, as `cx_grow`'s is (D158). */
__attribute__((cold, noinline)) CX_FN(void*, cx_deque_grow_to, (void* ptr, cx_usize* head, cx_usize* cap, cx_usize len, cx_usize extra,
                                                    cx_usize size));
CX_INLINE void* cx_deque_grow(void* ptr, cx_usize* head, cx_usize* cap, cx_usize len, cx_usize extra, cx_usize size) {
    if (__builtin_expect(extra <= *cap - len, 1)) return ptr;
    cx_usize h = *head, c = *cap;
    ptr = cx_deque_grow_to(ptr, &h, &c, len, extra, size);
    *head = h;
    *cap = c;
    return ptr;
}

/* Queues between threads, and the threads `Thread.spawn` starts, in calx_thread.c (D121). An end
 * of a queue is a pointer to it, whatever its messages are; the queue counts its ends and goes
 * with the last. A message moves in and out as `size` bytes, and `drop` frees what the ones left
 * in a queue own. */
typedef struct cx_queue cx_queue;
typedef struct cx_Sender {
    cx_queue* q;
} cx_Sender;
typedef struct cx_Receiver {
    cx_queue* q;
} cx_Receiver;
typedef struct cx_Thread {
    cx_u64 h; /* the thread's handle, or its pthread_t */
} cx_Thread;
CX_FN(cx_Receiver, cx_queue_new, (cx_usize size, void (*drop)(void*)));
CX_FN(cx_Sender, cx_queue_sender, (const cx_Receiver* r));
CX_FN(cx_Sender, cx_queue_share_sender, (const cx_Sender* s));
CX_FN(cx_Receiver, cx_queue_share_receiver, (const cx_Receiver* r));
/* Moves the message at `message` into the queue, or drops it if no receiver is left. */
CX_FN(void, cx_queue_send, (const cx_Sender* s, void* message, const char* at));
/* Moves the first message into `out`: if there is one (`next`), or once there is, unless every
 * sender has gone (`wait`), or `ns` goes by first (`wait_for`). Returns whether it did. */
CX_FN(cx_bool, cx_queue_next, (const cx_Receiver* r, void* out, const char* at));
CX_FN(cx_bool, cx_queue_wait, (const cx_Receiver* r, void* out, const char* at));
CX_FN(cx_bool, cx_queue_wait_for, (const cx_Receiver* r, void* out, cx_u64 ns, const char* at));
CX_FN(void, cx_drop_Sender, (cx_Sender* s));
CX_FN(void, cx_drop_Receiver, (cx_Receiver* r));
/* Runs `run(task)` on a new thread. `task` is the task, moved to memory from cx_alloc, which
 * `run` frees. */
CX_FN(cx_Thread, cx_thread_spawn, (void (*run)(void*), void* task));
CX_FN(void, cx_thread_join, (cx_Thread* t, const char* at));
CX_FN(void, cx_drop_Thread, (cx_Thread* t));
/* A sender's copy is another end of its queue, as `share()` makes (CLX-115). */
static inline __attribute__((nodebug)) cx_Sender cx_copy_Sender(const cx_Sender* s) { return cx_queue_share_sender(s); }
/* Never called, since a receiver and a thread can't be copied (D121), but a type's copy glue
 * names the copy of each of its fields. */
static inline __attribute__((nodebug)) cx_Receiver cx_copy_Receiver(const cx_Receiver* r) {
    (void)r;
    __builtin_trap();
}
static inline __attribute__((nodebug)) cx_Thread cx_copy_Thread(const cx_Thread* t) {
    (void)t;
    __builtin_trap();
}

/* std.memory's `Global<T>` (CLX-738), in calx_thread.c: one cell for each type a binary names,
 * found by `binary`, which is `&cx_global_cell` as that binary's code sees it, and by the name
 * `key` the compiler gives the type, and made the first time it's asked for. It holds at most one
 * value of `size` bytes, which moves in and out by copying its bytes, as a queue's message does,
 * and `drop` frees what a value left in it owns as the program ends. */
typedef struct cx_global cx_global;
CX_FN(cx_global*, cx_global_cell, (const void* binary, const char* key, cx_usize size, void (*drop)(void*)));
/* Moves the cell's value into `out` and returns 1, waiting while another thread has taken it and
 * not put it back. Returns 0 when it holds none, when this thread has it, or once the static
 * library it's in has stopped. */
CX_FN(cx_bool, cx_global_take, (cx_global* g, void* out, const char* at));
/* Moves the value at `value` into the cell. When the cell held one, moves that into `old` and
 * returns 1, for the caller to drop. */
CX_FN(cx_bool, cx_global_put, (cx_global* g, void* value, void* old, const char* at));
/* For calx_lib.c: a library the program opened or closed, by its `cx_lib_info.globals`. As the
 * library's last open is closed, the values in its cells are dropped, and its cells are given up. */
void cx_globals_opened(const void* binary);
void cx_globals_closed(const void* binary);

/* Libraries (D123), in calx_lib.c. A library built with `calx build --lib` has one symbol the
 * system can find, `cx_library`, which says what it was built with, fills in its pointers to the
 * program's runtime functions, and lists the functions it exports. Each export has its type as
 * Calx writes it, for messages, and a hash of its shape: its type with the fields and variants of
 * every type in it, so a struct that changed between the two builds doesn't match. */
typedef struct {
    const char* name;
    void* fn;
    const char* type;
    cx_u64 shape;
} cx_lib_export;
typedef struct {
    cx_u64 abi;      /* the compiler and runtime it was built with */
    cx_usize fns;    /* how many runtime functions it takes */
    void (*attach)(void* const* fns);
    const cx_lib_export* (*exports)(cx_usize* count);
    const void* globals; /* its `&cx_global_cell`, which names its `Global` cells */
} cx_lib_info;
/* A library that's open. Dropping one leaves the library loaded, since functions from it can
 * still be anywhere; `cx_lib_close` unloads it. */
typedef struct cx_Library {
    void* p;
} cx_Library;
/* Opens the library at `path`, or puts why it can't in `error`. */
CX_FN(cx_bool, cx_lib_open, (cx_str path, cx_Library* out, cx_String* error));
/* The function the library exports as `name`, if its type is `type` with that shape, or null
 * with why not in `error`. */
CX_FN(void*, cx_lib_find, (const cx_Library* lib, cx_str name, const char* type, cx_u64 shape, cx_String* error));
CX_FN(cx_bool, cx_lib_has, (const cx_Library* lib, cx_str name));
CX_FN(cx_str, cx_lib_path, (const cx_Library* lib));
CX_FN(void, cx_lib_close, (cx_Library* lib));
CX_FN(void, cx_drop_Library, (cx_Library* lib));
static inline __attribute__((nodebug)) cx_Library cx_copy_Library(const cx_Library* l) {
    (void)l;
    __builtin_trap();
}

/* C libraries, for std.c's `CLibrary` (CLX-477), in calx_clib.c. `cx_clib_open` gives the
 * system's handle, or null, leaving why for `cx_clib_error_len` and `cx_clib_error_copy`, per
 * thread. A name without a folder is found where the system finds libraries, and a path is from
 * the current folder. `cx_clib_symbol` gives the address of `name`, or null. */
CX_FN(void*, cx_clib_open, (const cx_u8* path, cx_usize len));
CX_FN(cx_usize, cx_clib_error_len, (void));
CX_FN(void, cx_clib_error_copy, (cx_u8* out));
CX_FN(void*, cx_clib_symbol, (void* lib, const cx_u8* name, cx_usize len));
CX_FN(void, cx_clib_close, (void* lib));
/* What both kinds of library are loaded with, which calx_lib.c calls too. `search` looks for a
 * name without a folder where the system keeps libraries, rather than in the current folder.
 * Fails with null, and the system's words in `why`. */
void* cx_dl_load(const cx_u8* path, cx_usize len, cx_bool search, cx_String* why);
void* cx_dl_symbol(void* h, const char* name);
void cx_dl_unload(void* h);

/* Arenas (D114). An arena hands out memory from the bottom of its newest chunk up, and frees it
 * all at once. The state is on the heap, so an `Arena` is one pointer, and the lists made from it
 * hold that pointer, never the `Arena` itself. The first chunk is made when it's first needed. */
typedef struct cx_arena_chunk cx_arena_chunk;
struct cx_arena_chunk {
    cx_arena_chunk* prev; /* the chunk before it, which is full */
    cx_usize size;        /* its size in bytes, this header included */
};
typedef struct cx_arena_state {
    cx_u8* top;            /* the first free byte in the newest chunk, or null before the first */
    cx_u8* end;            /* the end of the newest chunk */
    cx_arena_chunk* chunk; /* the newest chunk */
    cx_usize first;        /* the size of the first chunk */
    cx_usize full;         /* the bytes taken from the chunks before the newest */
} cx_arena_state;
typedef struct cx_Arena {
    cx_arena_state* s;
} cx_Arena;
/* An arena whose first chunk holds at least `first` bytes, 8 KiB if it's 0. */
CX_FN(cx_Arena, cx_arena_new, (cx_usize first));
CX_FN(void, cx_drop_Arena, (cx_Arena* a));
/* A new, empty arena with the same first chunk: nothing in an arena belongs to its value. */
CX_FN(cx_Arena, cx_copy_Arena, (const cx_Arena* a));
/* Frees everything taken from the arena. One that needed more than one chunk keeps a single
 * chunk as big as all of them, so the next round of the same work takes no new chunk. */
CX_FN(void, cx_arena_reset, (cx_Arena* a));
/* The bytes taken since the arena was made or reset, alignment included. */
CX_FN(cx_usize, cx_arena_used, (const cx_Arena* a));
/* Moves an arena list's buffer of `len` elements of `size` bytes to `bytes` from a new chunk. */
CX_FN(void*, cx_arena_more, (cx_arena_state* s, void* ptr, cx_usize len, cx_usize bytes, cx_usize size, cx_usize align));
/* Room for `extra` more elements of `size` bytes, aligned to `align`, in an arena list's buffer
 * of `*cap` holding `len`: grown in place if it's the newest block and its chunk has room, or
 * moved to new memory at least twice its size, and at least 64 bytes. Returns the buffer. All
 * but a new chunk is inline, so with `size` and `align` constants it's a few instructions. */
CX_INLINE void* cx_arena_grow(cx_arena_state* s, void* ptr, cx_usize* cap, cx_usize len, cx_usize extra, cx_usize size,
                              cx_usize align) {
    cx_usize unit = size ? size : 1;
    cx_usize max = ((cx_usize)-1 / 4) / unit;
    if (__builtin_expect(len > max || extra > max - len, 0)) cx_panic_capacity();
    cx_usize need = len + extra;
    if (need <= *cap) return ptr;
    cx_usize n = *cap <= max / 2 ? *cap * 2 : max;
    if (n < need) n = need;
    if (n < 64 / unit) n = 64 / unit;
    if (n < 4) n = 4;
    cx_u8* p = (cx_u8*)ptr;
    cx_usize old = *cap * size, bytes = n * size;
    *cap = n;
    /* The newest block grows where it is, while its chunk has room. */
    if (p && p + old == s->top && bytes - old <= (cx_usize)(s->end - s->top)) {
        s->top = p + bytes;
        return p;
    }
    if (s->top) {
        cx_usize pad = (cx_usize)(-(__UINTPTR_TYPE__)s->top & (align - 1));
        cx_usize room = (cx_usize)(s->end - s->top);
        if (pad <= room && bytes <= room - pad) {
            cx_u8* q = s->top + pad;
            s->top = q + bytes;
            if (len) __builtin_memcpy(q, p, len * size);
            return q;
        }
    }
    return cx_arena_more(s, p, len, bytes, size, align);
}
/* `sort` found that a hand-written `Order` contradicts itself (D102). */
CX_COLD CX_FN(void, cx_panic_order, (const char* at));

/* Strings. */
CX_INLINE cx_String cx_string_lit(const char* p, cx_usize len) {
    cx_String s = {(cx_u8*)p, len, 0};
    return s;
}
CX_INLINE cx_str cx_sv(cx_String s) {
    cx_str v = {s.ptr, s.len};
    return v;
}
/* The end of a pass of a loop whose body makes a list or a `String` that starts empty: its memory,
 * room for `*cap` elements of `size` bytes, waits for the next pass to start with. Past
 * CX_KEEP_BYTES it's freed as before, so a loop never holds on to much. */
#define CX_KEEP_BYTES 16384
CX_INLINE void* cx_keep(void* ptr, cx_usize* cap, cx_usize size) {
    if (__builtin_expect(*cap * size > CX_KEEP_BYTES, 0)) {
        cx_free(ptr, *cap * size);
        *cap = 0;
        return 0;
    }
    return ptr;
}
/* -1, 0 or 1, as `a` comes before, is the same as, or comes after `b`, byte by byte. For UTF-8
 * that's the order of the code points. */
CX_INLINE int cx_str_cmp(cx_str a, cx_str b) {
    cx_usize n = a.len < b.len ? a.len : b.len;
    if (n >= 8) {
        // Most strings differ in their first 8 bytes, which compare as one big-endian integer.
        cx_u64 x, y;
        __builtin_memcpy(&x, a.ptr, 8);
        __builtin_memcpy(&y, b.ptr, 8);
        if (x != y) return __builtin_bswap64(x) < __builtin_bswap64(y) ? -1 : 1;
        int c = __builtin_memcmp(a.ptr + 8, b.ptr + 8, n - 8);
        if (c) return c < 0 ? -1 : 1;
    } else {
        for (cx_usize i = 0; i < n; i++) {
            if (a.ptr[i] != b.ptr[i]) return a.ptr[i] < b.ptr[i] ? -1 : 1;
        }
    }
    return (a.len > b.len) - (a.len < b.len);
}
/* `xs.sort()` on a list of integers, `char`s, `rune`s or `bool`s, from calx_sort.h (D96). */
CX_FN(void, cx_sort_i8, (cx_i8* v, cx_usize n));
CX_FN(void, cx_sort_i16, (cx_i16* v, cx_usize n));
CX_FN(void, cx_sort_i32, (cx_i32* v, cx_usize n));
CX_FN(void, cx_sort_i64, (cx_i64* v, cx_usize n));
CX_FN(void, cx_sort_u8, (cx_u8* v, cx_usize n));
CX_FN(void, cx_sort_u16, (cx_u16* v, cx_usize n));
CX_FN(void, cx_sort_u32, (cx_u32* v, cx_usize n));
CX_FN(void, cx_sort_u64, (cx_u64* v, cx_usize n));
CX_FN(void, cx_sort_usize, (cx_usize* v, cx_usize n));
CX_FN(void, cx_sort_char, (cx_char* v, cx_usize n));
CX_FN(void, cx_sort_rune, (cx_rune* v, cx_usize n));
CX_FN(void, cx_sort_bool, (cx_bool* v, cx_usize n));
/* `xs.sort_by(|a, b| a.total_cmp(b))` on a list of floats, or `b.total_cmp(a)` with `descending`
 * set, from calx_sort.c (CLX-292). */
CX_FN(void, cx_sort_total_f32, (cx_f32* v, cx_usize n, cx_bool descending));
CX_FN(void, cx_sort_total_f64, (cx_f64* v, cx_usize n, cx_bool descending));
/* The capacity of a `String` that views bytes it doesn't own, which aren't a literal's: a part a
 * loop over `split` or `lines` gives. It's never freed, and `copy` copies it, where a capacity of 0,
 * a literal's, is shared. Only the top bit is set, so a drop's test costs what it did. */
#define CX_VIEW_CAP ((cx_usize)1 << (sizeof(cx_usize) * 8 - 1))
/* A `str` passed for a `String` parameter that's only looked at (CLX-141): a view of its bytes,
 * since a `str` can be a part of memory something else owns. */
CX_INLINE cx_String cx_str_view(cx_str s) {
    cx_String v = {(cx_u8*)s.ptr, s.len, CX_VIEW_CAP};
    return v;
}
CX_INLINE void cx_drop_String(cx_String* s) {
    if ((cx_isize)s->cap > 0) cx_free(s->ptr, s->cap);
}
/* The end of a pass of a loop for a `String` it starts empty, as `cx_keep` is for a list. One that's
 * a literal's or a view by then leaves nothing. */
CX_INLINE void cx_keep_String(cx_String* kept, cx_String* s) {
    if (s->cap - 1 < CX_KEEP_BYTES) {
        kept->ptr = s->ptr;
        kept->cap = s->cap;
    } else {
        cx_drop_String(s);
    }
}
CX_FN(cx_String, cx_copy_String, (const cx_String* s));
/* Copies `n` bytes. Most text is short, and memcpy is a call into another library, on Windows
 * through a pointer, that works out how to copy each time. Up to 32 bytes are read before any is
 * written, in two parts that overlap. A constant `n` is left to the compiler. */
static __attribute__((noinline, unused)) void cx_copy_bytes(cx_u8* to, const cx_u8* from, cx_usize n) {
    if (n > 32) {
        __builtin_memcpy(to, from, n);
    } else if (n >= 16) {
        cx_u64 a[2], b[2];
        __builtin_memcpy(a, from, 16);
        __builtin_memcpy(b, from + n - 16, 16);
        __builtin_memcpy(to, a, 16);
        __builtin_memcpy(to + n - 16, b, 16);
    } else if (n >= 8) {
        cx_u64 a, b;
        __builtin_memcpy(&a, from, 8);
        __builtin_memcpy(&b, from + n - 8, 8);
        __builtin_memcpy(to, &a, 8);
        __builtin_memcpy(to + n - 8, &b, 8);
    } else if (n >= 4) {
        cx_u32 a, b;
        __builtin_memcpy(&a, from, 4);
        __builtin_memcpy(&b, from + n - 4, 4);
        __builtin_memcpy(to, &a, 4);
        __builtin_memcpy(to + n - 4, &b, 4);
    } else if (n) {
        cx_u8 a = from[0], b = from[n / 2], c = from[n - 1];
        to[0] = a, to[n / 2] = b, to[n - 1] = c;
    }
}
CX_INLINE void cx_copy(cx_u8* to, const cx_u8* from, cx_usize n) {
    if (__builtin_constant_p(n)) __builtin_memcpy(to, from, n);
    else cx_copy_bytes(to, from, n);
}
/* Inline fast path for `String.copy()`: literals and interned strings (`cap == 0`) copy in 1 cycle
 * without a function call; owned strings allocate and memcpy inline. */
CX_INLINE cx_String cx_copy_String_fast(const cx_String* s) {
    if (s->cap == 0) return *s;
    if (s->len == 0) {
        cx_String z = {0, 0, 0};
        return z;
    }
    cx_u8* p = (cx_u8*)cx_alloc(s->len);
    cx_copy(p, s->ptr, s->len);
    cx_String r = {p, s->len, s->len};
    return r;
}
/* A `String` that owns a copy of the bytes. */
CX_FN(cx_String, cx_string_from, (cx_str s));
/* A `var` String that may hold a view of text that outlives it (CLX-310). Where it moves, a view's
 * bytes are copied into a string of its own, so it can outlive the text too; one that owns its
 * bytes, or a literal's, moves as it is. */
CX_INLINE cx_String cx_string_owned(cx_String s) {
    return (cx_isize)s.cap < 0 ? cx_string_from(cx_sv(s)) : s;
}
/* A part, `v`, of such a var, whose capacity is `cap`, given back to it: a view where the var is a
 * view or a literal, whose bytes outlast it, and a copy where it owns them, as the assignment frees
 * them. */
CX_INLINE cx_String cx_string_part_of(cx_str v, cx_usize cap) {
    if (cap == 0) {
        cx_String lit = {(cx_u8*)v.ptr, v.len, 0};
        return lit;
    }
    return (cx_isize)cap < 0 ? cx_str_view(v) : cx_string_from(v);
}

/* A `String` key as a `Map` or `Set` keeps it in its slot, in 16 bytes (CLX-316). A key of up to
 * 15 bytes is in the key itself: its bytes, then zeros, with 0x80 | its length in the last byte, so
 * finding it allocates nothing, and comparing it is two words, with no pointer to follow. A longer
 * one is a pointer to its bytes, which the key owns, allocated at exactly their length so a free
 * knows the size, and the length, below 2^56, so the last byte, the length's top one, is 0. */
typedef union {
    struct {
        cx_u8* ptr;
#if __SIZEOF_POINTER__ == 4
        cx_u32 _pad;
#endif
        cx_u64 len;
    } h;
    cx_u8 b[16];
    cx_u64 w[2];
} cx_skey;
_Static_assert(sizeof(cx_skey) == 16 && __builtin_offsetof(cx_skey, h.len) == 8 && __BYTE_ORDER__ == __ORDER_LITTLE_ENDIAN__,
               "cx_skey's last byte is its length's top byte");
#define CX_SKEY_SHORT 15
CX_INLINE cx_bool cx_skey_short(const cx_skey* k) { return (k->b[15] & 0x80) != 0; }
/* The key `s` would be, to look for: a short one in place, and a long one pointing at `s`'s own
 * bytes. A short one's bytes are read as words that overlap, never past its end. */
CX_INLINE cx_skey cx_skey_probe(cx_str s) {
    cx_skey k;
    cx_usize n = s.len;
    const cx_u8* p = s.ptr;
    if (n > CX_SKEY_SHORT) {
        k.h.ptr = (cx_u8*)p;
#if __SIZEOF_POINTER__ == 4
        k.h._pad = 0;
#endif
        k.h.len = (cx_u64)n;
        return k;
    }
    cx_u64 lo = 0, hi = 0;
    if (n >= 8) {
        __builtin_memcpy(&lo, p, 8);
        if (n > 8) {
            __builtin_memcpy(&hi, p + n - 8, 8);
            hi >>= 8 * (16 - n);
        }
    } else if (n >= 4) {
        cx_u32 a, b;
        __builtin_memcpy(&a, p, 4);
        __builtin_memcpy(&b, p + n - 4, 4);
        lo = (cx_u64)a | ((cx_u64)b << (8 * (n - 4)));
    } else if (n) {
        lo = (cx_u64)p[0] | ((cx_u64)p[n >> 1] << (8 * (n >> 1))) | ((cx_u64)p[n - 1] << (8 * (n - 1)));
    }
    k.w[0] = lo;
    k.w[1] = hi | ((cx_u64)(0x80 | n) << 56);
    return k;
}
/* Whether the key in a slot, `k`, is the one `q`, from `cx_skey_probe`, is for. A short key and a
 * long one never have the same last word: one's top byte has 0x80 set, and the other's is 0. */
CX_INLINE cx_bool cx_str_eq(cx_str a, cx_str b);
CX_INLINE cx_bool cx_skey_eq(const cx_skey* k, const cx_skey* q) {
    if (k->w[1] != q->w[1]) return 0;
    if (cx_skey_short(q)) return k->w[0] == q->w[0];
    cx_str a = {k->h.ptr, (cx_usize)k->h.len};
    cx_str b = {q->h.ptr, (cx_usize)q->h.len};
    return cx_str_eq(a, b);
}
/* The key's text, where it is: in the key for a short one. */
CX_INLINE cx_str cx_skey_str(const cx_skey* k) {
    cx_str s;
    if (cx_skey_short(k)) {
        s.ptr = k->b;
        s.len = k->b[15] & 0x7f;
    } else {
        s.ptr = k->h.ptr;
        s.len = (cx_usize)k->h.len;
    }
    return s;
}
/* A view of the key, for a loop or a lookup to hand out: a `String` that doesn't own its bytes. */
CX_INLINE cx_String cx_skey_view(const cx_skey* k) { return cx_str_view(cx_skey_str(k)); }
/* A long key from `s`, which it takes. */
CX_FN(cx_skey, cx_skey_long, (cx_String s));
/* The key a table keeps for `s`, which it takes: a short one's bytes are copied into it and its
 * buffer freed. */
CX_INLINE cx_skey cx_skey_own(cx_String s) {
    if (s.len > CX_SKEY_SHORT) return cx_skey_long(s);
    cx_skey k = cx_skey_probe(cx_sv(s));
    cx_drop_String(&s);
    return k;
}
CX_INLINE void cx_drop_skey(cx_skey* k) {
    if (!cx_skey_short(k)) cx_free(k->h.ptr, (cx_usize)k->h.len);
}
CX_INLINE cx_skey cx_copy_skey(const cx_skey* k) {
    if (cx_skey_short(k)) return *k;
    cx_skey r;
    cx_usize n = (cx_usize)k->h.len;
    r.h.ptr = (cx_u8*)cx_alloc(n);
    __builtin_memcpy(r.h.ptr, k->h.ptr, n);
#if __SIZEOF_POINTER__ == 4
    r.h._pad = 0;
#endif
    r.h.len = n;
    return r;
}
/* The key as a `String` of its own, for one taken out of its table, which then drops nothing. */
CX_INLINE cx_String cx_skey_take(const cx_skey* k) {
    if (cx_skey_short(k)) return cx_string_from(cx_skey_str(k));
    cx_usize n = (cx_usize)k->h.len;
    cx_String s = {k->h.ptr, n, n};
    return s;
}
/* `s.interned()`: a `String` with a capacity of 0, as a literal's, sharing one copy of a short
 * text that's never freed with every other interned string of it, or a copy past the limits. */
CX_FN(cx_String, cx_string_interned, (cx_str s));
/* Makes room for `extra` more bytes in a string's buffer of `*cap`, holding `len`, as `cx_grow_to`
 * does a list's: twice the size, or 16 bytes to start. A literal's string has a capacity of 0 and
 * doesn't own its bytes, so it comes here for any push, and they're copied into a buffer of its
 * own. Only the check for room is inline, and the call is given copies, so a string in a local
 * stays in registers (D160). */
__attribute__((cold, noinline)) CX_FN(cx_u8*, cx_string_grow_to, (cx_u8* ptr, cx_usize* cap, cx_usize len, cx_usize extra));
/* Adds a rune when there's no room for 4 bytes, given copies, as `cx_string_grow_to` is. */
CX_FN(cx_u8*, cx_string_push_rune_to, (cx_u8* ptr, cx_usize* cap, cx_usize* len, cx_rune r));
CX_INLINE void cx_string_push_bytes(cx_String* s, const cx_u8* p, cx_usize n) {
    if (n == 0) return;
    cx_u8* ptr = s->ptr;
    cx_usize len = s->len, cap = s->cap;
    /* Neither length is past half the address space, so the sum doesn't wrap. */
    if (__builtin_expect(len + n > cap, 0)) {
        ptr = cx_string_grow_to(ptr, &cap, len, n);
        s->ptr = ptr;
        s->cap = cap;
    }
    cx_copy(ptr + len, p, n);
    s->len = len + n;
}
CX_INLINE void cx_string_push_rune(cx_String* s, cx_rune r) {
    cx_u8* ptr = s->ptr;
    cx_usize len = s->len, cap = s->cap;
    if (__builtin_expect(len + 4 <= cap, 1)) {
        if (r < 0x80) {
            ptr[len] = (cx_u8)r;
            s->len = len + 1;
            return;
        }
        /* 2 to 4 bytes, with no branch on how many, since text that isn't ASCII mixes them and
         * a branch would guess wrong. All 4 are written, and the length takes the ones that count:
         * `n - 1` continuation bytes of 6 bits each after a lead byte that holds the rest. */
        cx_u32 n = 2 + (r >= 0x800) + (r >= 0x10000), shift = 6 * (n - 1);
        ptr[len] = (cx_u8)(((0xF0E0C000u >> (8 * (n - 1))) & 0xFF) | (r >> shift));
        ptr[len + 1] = (cx_u8)(0x80 | ((r >> (shift - 6)) & 0x3F));
        ptr[len + 2] = (cx_u8)(0x80 | ((r >> ((shift - 12) & 31)) & 0x3F));
        ptr[len + 3] = (cx_u8)(0x80 | ((r >> ((shift - 18) & 31)) & 0x3F));
        s->len = len + n;
        return;
    }
    s->ptr = cx_string_push_rune_to(ptr, &cap, &len, r);
    s->cap = cap;
    s->len = len;
}
CX_FN(void, cx_string_reserve, (cx_String* s, cx_usize extra));
CX_INLINE void cx_string_push_str(cx_String* s, cx_str v) { cx_string_push_bytes(s, v.ptr, v.len); }
CX_INLINE void cx_string_clear(cx_String* s) {
    if (s->cap) {
        s->len = 0;
    } else {
        s->ptr = 0;
        s->len = 0;
    }
}
/* `s.truncate(n)`: the first `n` bytes, where `n` is where a rune starts. A literal's string keeps
 * pointing at the literal, whose bytes its first push copies. */
CX_COLD CX_FN(void, cx_panic_truncate, (cx_usize n, cx_usize length, const char* at));
CX_INLINE void cx_string_truncate(cx_String* s, cx_usize n, const char* at) {
    if (n >= s->len) return;
    if (__builtin_expect((s->ptr[n] & 0xC0) == 0x80, 0)) cx_panic_truncate(n, s->len, at);
    s->len = n;
}
CX_FN(cx_bool, cx_str_contains, (cx_str hay, cx_str needle));
/* Whether the bytes are UTF-8: no overlong forms, surrogates, or values past U+10FFFF. */
CX_FN(cx_bool, cx_utf8_valid, (const cx_u8* p, cx_usize n));
CX_FN(cx_usize, cx_bytes_below, (const cx_u8* p, cx_usize n, cx_u8 limit));
#if defined(__x86_64__)
typedef char cx_v16 __attribute__((vector_size(16)));
typedef short cx_v8i16 __attribute__((vector_size(16)));
typedef int cx_v4i32 __attribute__((vector_size(16)));
typedef cx_u32 cx_v4u32 __attribute__((vector_size(16)));
#if defined(__AVX2__)
typedef char cx_v32 __attribute__((vector_size(32)));
typedef short cx_v16i16 __attribute__((vector_size(32)));
typedef int cx_v8i32 __attribute__((vector_size(32)));
typedef cx_u32 cx_v8u32 __attribute__((vector_size(32)));
#endif
#elif defined(__aarch64__)
typedef cx_u8 cx_v16 __attribute__((vector_size(16)));
typedef cx_u16 cx_v16h __attribute__((vector_size(16)));
typedef cx_u8 cx_v8 __attribute__((vector_size(8)));
#endif

/* Java's String.hashCode and length(), over the UTF-16 units the text stands for. */
__attribute__((pure)) CX_FN(cx_i32, cx_str_java_hash, (cx_str s));
__attribute__((pure)) CX_FN(cx_usize, cx_str_utf16_len, (cx_str s));
/* Inline SIMD (SSSE3/SSE4.1 16-byte pmaddubsw+pmaddwd+pmulld) + SWAR (8/4-byte radix-31 tree
 * folding) fast path for Java's String.hashCode(). Falls back to `cx_str_java_hash` only if a
 * non-ASCII byte is encountered. Bit-exact with Java's UTF-16 hashCode. */
CX_INLINE cx_i32 cx_str_java_hash_fast(cx_str s) {
    const cx_u8* p = s.ptr;
    cx_usize n = s.len, i = 0;
    cx_u32 h = 0;
    const cx_u32 p4 = 923521u;         /* 31^4 */
    const cx_u32 p8 = p4 * p4;         /* 31^8 mod 2^32 */
#if defined(__x86_64__) && defined(__SSSE3__) && defined(__SSE4_1__)
    const cx_u32 p12 = p8 * p4;        /* 31^12 mod 2^32 */
    const cx_u32 p16 = p8 * p8;        /* 31^16 mod 2^32 */
#if defined(__AVX2__)
    if (n >= 32) {
        const cx_u32 p20 = p16 * p4;
        const cx_u32 p24 = p16 * p8;
        const cx_u32 p28 = p16 * p12;
        const cx_u32 p32 = p16 * p16;
        const cx_v32 k32_pair = {31, 1, 31, 1, 31, 1, 31, 1, 31, 1, 31, 1, 31, 1, 31, 1,
                                 31, 1, 31, 1, 31, 1, 31, 1, 31, 1, 31, 1, 31, 1, 31, 1};
        const cx_v16i16 k32_quad = {961, 1, 961, 1, 961, 1, 961, 1, 961, 1, 961, 1, 961, 1, 961, 1};
        const cx_v8u32 k32_pow = {p28, p24, p20, p16, p12, p8, p4, 1u};
        while (i + 32 <= n) {
            cx_v32 v;
            __builtin_memcpy(&v, p + i, 32);
            if (__builtin_expect(__builtin_ia32_pmovmskb256(v) != 0, 0)) return cx_str_java_hash(s);
            cx_v16i16 pairs = __builtin_ia32_pmaddubsw256(v, k32_pair);
            cx_v8i32 quads = __builtin_ia32_pmaddwd256(pairs, k32_quad);
            cx_v8u32 wq = (cx_v8u32)quads * k32_pow;
            cx_u32 lo4 = (wq[0] + wq[4]) + (wq[1] + wq[5]);
            cx_u32 hi4 = (wq[2] + wq[6]) + (wq[3] + wq[7]);
            h = h * p32 + (lo4 + hi4);
            i += 32;
        }
    }
#endif
    const cx_v16 k_pair = {31, 1, 31, 1, 31, 1, 31, 1, 31, 1, 31, 1, 31, 1, 31, 1};
    const cx_v8i16 k_quad = {961, 1, 961, 1, 961, 1, 961, 1};
    const cx_v4u32 k_pow = {p12, p8, p4, 1u};
    while (i + 16 <= n) {
        cx_v16 v;
        __builtin_memcpy(&v, p + i, 16);
        if (__builtin_expect(__builtin_ia32_pmovmskb128(v) != 0, 0)) return cx_str_java_hash(s);
        cx_v8i16 pairs = __builtin_ia32_pmaddubsw128(v, k_pair);
        cx_v4i32 quads = __builtin_ia32_pmaddwd128(pairs, k_quad);
        cx_v4u32 wq = (cx_v4u32)quads * k_pow;
        h = h * p16 + ((wq[0] + wq[2]) + (wq[1] + wq[3]));
        i += 16;
    }
#endif
    while (i + 8 <= n) {
        cx_u64 w;
        __builtin_memcpy(&w, p + i, 8);
        if (__builtin_expect((w & 0x8080808080808080ull) != 0, 0)) return cx_str_java_hash(s);
        cx_u64 e = w & 0x00FF00FF00FF00FFull;
        cx_u64 o = (w >> 8) & 0x00FF00FF00FF00FFull;
        cx_u64 pairs = (e << 5) - e + o;
        cx_u64 lo = pairs & 0x0000FFFF0000FFFFull;
        cx_u64 hi = (pairs >> 16) & 0x0000FFFF0000FFFFull;
        cx_u64 quads = lo * 961ull + hi;
        h = h * p8 + (cx_u32)quads * p4 + (cx_u32)(quads >> 32);
        i += 8;
    }
    if (i + 4 <= n) {
        cx_u32 w4;
        __builtin_memcpy(&w4, p + i, 4);
        if (__builtin_expect((w4 & 0x80808080u) != 0, 0)) return cx_str_java_hash(s);
        cx_u32 e4 = w4 & 0x00FF00FFu;
        cx_u32 o4 = (w4 >> 8) & 0x00FF00FFu;
        cx_u32 p4v = (e4 << 5) - e4 + o4;
        h = h * p4 + (p4v & 0xFFFFu) * 961u + (p4v >> 16);
        i += 4;
    }
    while (i < n) {
        cx_u8 b = p[i];
        if (__builtin_expect(b >= 0x80, 0)) return cx_str_java_hash(s);
        h = h * 31u + b;
        i++;
    }
    return (cx_i32)h;
}
/* The rune at `*i` in UTF-8 that's known to be valid, moving `*i` past it. */
CX_INLINE cx_rune cx_utf8_next(const cx_u8* p, cx_usize* i) {
    cx_u32 b = p[*i];
    if (b < 0x80) {
        *i += 1;
        return b;
    }
    if (b < 0xE0) {
        cx_rune r = ((b & 0x1F) << 6) | (p[*i + 1] & 0x3F);
        *i += 2;
        return r;
    }
    if (b < 0xF0) {
        cx_rune r = ((b & 0x0F) << 12) | ((cx_u32)(p[*i + 1] & 0x3F) << 6) | (p[*i + 2] & 0x3F);
        *i += 3;
        return r;
    }
    cx_rune r = ((b & 0x07) << 18) | ((cx_u32)(p[*i + 1] & 0x3F) << 12) | ((cx_u32)(p[*i + 2] & 0x3F) << 6) | (p[*i + 3] & 0x3F);
    *i += 4;
    return r;
}
/* The UTF-16 unit at `*i`, as Java sees the text. A rune past U+FFFF gives its high surrogate,
 * and leaves the low one in `*low` for the next call. */
CX_INLINE cx_char cx_utf16_next(const cx_u8* p, cx_usize* i, cx_char* low) {
    if (*low) {
        cx_char c = *low;
        *low = 0;
        return c;
    }
    cx_rune r = cx_utf8_next(p, i);
    if (r < 0x10000) return (cx_char)r;
    r -= 0x10000;
    *low = (cx_char)(0xDC00 | (r & 0x3FF));
    return (cx_char)(0xD800 | (r >> 10));
}

/* `T.parse(text)`. Integers follow Java's Integer.parseInt: an optional sign (no `-` for unsigned
 * types), then ASCII digits, in range. Floats follow Double.parseDouble's grammar, and round
 * correctly. On failure they set `*out` to 0 and return 0. */
CX_FN(cx_bool, cx_parse_i64, (cx_str s, cx_i64 lo, cx_i64 hi, cx_i64* out));
CX_FN(cx_bool, cx_parse_u64, (cx_str s, cx_u64 hi, cx_u64* out));
CX_FN(cx_bool, cx_parse_i64_radix, (cx_str s, cx_u32 radix, cx_i64 lo, cx_i64 hi, cx_i64* out));
CX_FN(cx_bool, cx_parse_u64_radix, (cx_str s, cx_u32 radix, cx_u64 hi, cx_u64* out));
CX_COLD CX_FN(void, cx_panic_radix, (cx_u32 radix, const char* at));

/* Floats come from the runtime's own code, the same bits on every platform (calx_fparse.c,
 * CLX-137). A decimal written plainly, with a sign, a '.' and an exponent perhaps, and 19
 * significant digits or fewer, which is most of them, is read here, inline, in one pass, eight
 * digits at a time; with a significand of up to 2^53 (2^24 for f32) and a power of ten up to
 * 10^22 (10^10), both exact, it's one rounding. The rest go to the runtime: the bits of
 * w * 10^q from a product with a table, and everything else, as `cx_parse_float_rest`. */
CX_FN(cx_u64, cx_parse_float_wq, (cx_u64 w, cx_i64 q, const cx_u8* sig, cx_usize n, cx_i64 exp10, int f32));
CX_FN(cx_bool, cx_parse_float_rest, (cx_str s, int f32, cx_u64* bits));
static const double cx_exact_pow10[23] = {1e0,  1e1,  1e2,  1e3,  1e4,  1e5,  1e6,  1e7,  1e8,  1e9,  1e10, 1e11,
                                          1e12, 1e13, 1e14, 1e15, 1e16, 1e17, 1e18, 1e19, 1e20, 1e21, 1e22};
static const float cx_exact_pow10f[11] = {1e0f, 1e1f, 1e2f, 1e3f, 1e4f, 1e5f, 1e6f, 1e7f, 1e8f, 1e9f, 1e10f};
CX_INLINE cx_u64 cx_read8(const cx_u8* p) {
    cx_u64 v;
    __builtin_memcpy(&v, p, 8);  /* little-endian, as every platform Calx runs on is */
    return v;
}
/* Whether all 8 bytes are digits: none above '9' once 0x46 is added, and none below '0'. */
CX_INLINE int cx_eight_digits(cx_u64 v) {
    return (((v + 0x4646464646464646ull) | (v - 0x3030303030303030ull)) & 0x8080808080808080ull) == 0;
}
/* The number 8 digit bytes write, the first most significant: pairs, then fours, then all eight,
 * each step one multiply. */
CX_INLINE cx_u64 cx_eight_value(cx_u64 v) {
    v -= 0x3030303030303030ull;
    v = v * 10 + (v >> 8);
    v = (((v & 0x000000FF000000FFull) * 0x000F424000000064ull) + (((v >> 16) & 0x000000FF000000FFull) * 0x0000271000000001ull)) >> 32;
    return (cx_u32)v;
}
CX_INLINE cx_bool cx_parse_float(cx_str s, int f32, cx_u64* bits) {
    const cx_u8 *p = s.ptr, *end = s.ptr + s.len;
    cx_u64 sign = 0;
    if (p < end && (*p == '-' || *p == '+')) sign = *p++ == '-';
    const cx_u8* start = p;
    cx_u64 w = 0;
    while (end - p >= 8 && cx_eight_digits(cx_read8(p))) {
        w = w * 100000000 + cx_eight_value(cx_read8(p));
        p += 8;
    }
    while (p < end && (cx_u8)(*p - '0') < 10) w = w * 10 + (cx_u64)(*p++ - '0');
    cx_i64 digits = p - start, q = 0;
    if (p < end && *p == '.') {
        const cx_u8* frac = ++p;
        while (end - p >= 8 && cx_eight_digits(cx_read8(p))) {
            w = w * 100000000 + cx_eight_value(cx_read8(p));
            p += 8;
        }
        while (p < end && (cx_u8)(*p - '0') < 10) w = w * 10 + (cx_u64)(*p++ - '0');
        q = frac - p;
        digits -= q;
    }
    const cx_u8* sig_end = p;
    cx_i64 exp10 = 0;
    if (p < end && (*p | 0x20) == 'e') {
        p++;
        int neg = 0;
        if (p < end && (*p == '-' || *p == '+')) neg = *p++ == '-';
        if (p == end || (cx_u8)(*p - '0') >= 10) return cx_parse_float_rest(s, f32, bits);
        while (p < end && (cx_u8)(*p - '0') < 10) {
            if (exp10 < 100000000) exp10 = exp10 * 10 + (*p - '0');
            p++;
        }
        if (neg) exp10 = -exp10;
    }
    if (p != end || digits == 0) return cx_parse_float_rest(s, f32, bits);
    if (digits > 19) {
        /* Leading zeros don't count, and w is right if what's left is 19 digits or fewer. */
        const cx_u8* z = start;
        while (z < sig_end && (*z == '0' || *z == '.')) digits -= *z++ == '0';
        if (digits > 19) return cx_parse_float_rest(s, f32, bits);
    }
    q += exp10;
    cx_u64 r;
    if (w == 0 || q + 19 <= (f32 ? -46 : -324)) {
        r = 0;  /* nearer 0 than the least subnormal */
    } else if (q >= (f32 ? 39 : 309)) {
        r = f32 ? 0x7f800000u : 0x7ff0000000000000ull;  /* past the greatest float */
    } else if (!f32 && w <= ((cx_u64)1 << 53) && q >= -22 && q <= 22) {
        double v = (double)w;
        if (q < 0) v /= cx_exact_pow10[-q];
        else if (q > 0) v *= cx_exact_pow10[q];
        __builtin_memcpy(&r, &v, 8);
    } else if (f32 && w <= ((cx_u64)1 << 24) && q >= -10 && q <= 10) {
        float v = (float)w;
        if (q < 0) v /= cx_exact_pow10f[-q];
        else if (q > 0) v *= cx_exact_pow10f[q];
        cx_u32 b;
        __builtin_memcpy(&b, &v, 4);
        r = b;
    } else {
        r = cx_parse_float_wq(w, q, start, (cx_usize)(sig_end - start), exp10, f32);
    }
    *bits = r | sign << (f32 ? 31 : 63);
    return 1;
}
CX_INLINE cx_bool cx_parse_f64(cx_str s, cx_f64* out) {
    cx_u64 bits = 0;
    cx_bool ok = cx_parse_float(s, 0, &bits);
    __builtin_memcpy(out, &bits, 8);
    return ok;
}
CX_INLINE cx_bool cx_parse_f32(cx_str s, cx_f32* out) {
    cx_u64 bits = 0;
    cx_bool ok = cx_parse_float(s, 1, &bits);
    cx_u32 b = (cx_u32)bits;
    __builtin_memcpy(out, &b, 4);
    return ok;
}
CX_INLINE cx_bool cx_str_starts_with(cx_str s, cx_str p) {
    return p.len <= s.len && (p.len == 0 || __builtin_memcmp(s.ptr, p.ptr, p.len) == 0);
}
CX_INLINE cx_bool cx_str_ends_with(cx_str s, cx_str p) {
    return p.len <= s.len && (p.len == 0 || __builtin_memcmp(s.ptr + s.len - p.len, p.ptr, p.len) == 0);
}

/* Interpolation into a `String`: between `cx_fmt_begin` and `cx_fmt_end`, the print functions
 * add to the string instead of writing output. They nest. */
CX_FN(cx_String*, cx_fmt_begin, (cx_String* s));
CX_FN(void, cx_fmt_end, (cx_String* previous));

/* Whether two strings hold the same bytes, for string patterns and map lookups. Short strings
 * (<= 32 bytes, covering most identifiers and keys) compare inline with overlapping vector/word
 * loads instead of calling out-of-line `memcmp`. */
CX_INLINE cx_bool cx_str_eq(cx_str a, cx_str b) {
    cx_usize n = a.len;
    if (n != b.len) return 0;
    const cx_u8* p = a.ptr;
    const cx_u8* q = b.ptr;
    if (p == q || n == 0) return 1;
    if (__builtin_expect(n <= 32, 1)) {
        if (n >= 16) {
#if defined(__x86_64__)
            cx_v16 a0, a1, b0, b1;
            __builtin_memcpy(&a0, p, 16);
            __builtin_memcpy(&b0, q, 16);
            __builtin_memcpy(&a1, p + n - 16, 16);
            __builtin_memcpy(&b1, q + n - 16, 16);
            return __builtin_ia32_pmovmskb128((cx_v16)((a0 == b0) & (a1 == b1))) == 0xFFFF;
#else
            cx_u64 a0, a1, a2, a3, b0, b1, b2, b3;
            __builtin_memcpy(&a0, p, 8);
            __builtin_memcpy(&b0, q, 8);
            __builtin_memcpy(&a1, p + 8, 8);
            __builtin_memcpy(&b1, q + 8, 8);
            __builtin_memcpy(&a2, p + n - 16, 8);
            __builtin_memcpy(&b2, q + n - 16, 8);
            __builtin_memcpy(&a3, p + n - 8, 8);
            __builtin_memcpy(&b3, q + n - 8, 8);
            return (((a0 ^ b0) | (a1 ^ b1)) | ((a2 ^ b2) | (a3 ^ b3))) == 0;
#endif
        }
        if (n >= 8) {
            cx_u64 a0, a1, b0, b1;
            __builtin_memcpy(&a0, p, 8);
            __builtin_memcpy(&b0, q, 8);
            __builtin_memcpy(&a1, p + n - 8, 8);
            __builtin_memcpy(&b1, q + n - 8, 8);
            return ((a0 ^ b0) | (a1 ^ b1)) == 0;
        }
        if (n >= 4) {
            cx_u32 a0, a1, b0, b1;
            __builtin_memcpy(&a0, p, 4);
            __builtin_memcpy(&b0, q, 4);
            __builtin_memcpy(&a1, p + n - 4, 4);
            __builtin_memcpy(&b1, q + n - 4, 4);
            return ((a0 ^ b0) | (a1 ^ b1)) == 0;
        }
        return p[0] == q[0] && p[n >> 1] == q[n >> 1] && p[n - 1] == q[n - 1];
    }
    return __builtin_memcmp(p, q, n) == 0;
}

/* `s[lo..hi]`, or `s[lo..=hi]` with `inclusive`: the bytes from `lo` up to `hi`, which must be in
 * order, in the text, and where runes start (D117). */
CX_COLD CX_FN(void, cx_panic_slice, (cx_str s, cx_usize lo, cx_usize hi, cx_bool inclusive, const char* at));
CX_INLINE cx_bool cx_utf8_starts_at(cx_str s, cx_usize k) { return k == s.len || (s.ptr[k] & 0xC0) != 0x80; }
CX_INLINE cx_str cx_str_slice(cx_str s, cx_usize lo, cx_usize hi, cx_bool inclusive, const char* at) {
    cx_usize end = hi + (inclusive ? 1 : 0);
    if (__builtin_expect(lo > end || end > s.len || end < hi || !cx_utf8_starts_at(s, lo) || !cx_utf8_starts_at(s, end), 0)) {
        cx_panic_slice(s, lo, hi, inclusive, at);
    }
    return (cx_str){s.ptr + lo, end - lo};
}
/* `xs[lo..hi]` of a list or an array of `length` elements, or `xs[lo..=hi]` with `inclusive`:
 * where the elements copied end, after checking that the range is in order and inside. */
CX_COLD CX_FN(void, cx_panic_elements, (cx_usize lo, cx_usize hi, cx_bool inclusive, cx_usize length, const char* at));
CX_INLINE cx_usize cx_slice_end(cx_usize lo, cx_usize hi, cx_bool inclusive, cx_usize length, const char* at) {
    cx_usize end = hi + (inclusive ? 1 : 0);
    if (__builtin_expect(lo > end || end > length || end < hi, 0)) cx_panic_elements(lo, hi, inclusive, length, at);
    return end;
}
/* Where `needle` first or last starts in `hay`, a byte offset, or CX_NOT_FOUND. Both are UTF-8,
 * so a match starts where a rune does. `""` is found at 0, or last at the end. */
CX_FN(cx_usize, cx_str_find, (cx_str hay, cx_str needle));
CX_FN(cx_usize, cx_str_find_last, (cx_str hay, cx_str needle));
/* Where the `n` bytes at `needle` first are in the `len` at `hay`, or CX_NOT_FOUND. */
CX_FN(cx_usize, cx_bytes_find, (const cx_u8* hay, cx_usize len, const cx_u8* needle, cx_usize n));
/* The same, for a needle looked for again and again: which of its bytes is likely rarest is worked
 * out once by `cx_bytes_rare`, and passed as `k`. */
CX_FN(cx_usize, cx_bytes_rare, (const cx_u8* needle, cx_usize n));
CX_FN(cx_usize, cx_bytes_find_rare, (const cx_u8* hay, cx_usize len, const cx_u8* needle, cx_usize n, cx_usize k));
/* For std.regex: the first byte from `from` that's in `set`, or `len`. */
CX_FN(cx_usize, cx_rx_skip, (const cx_u8* hay, cx_usize len, cx_usize from, const cx_u8* set, cx_u32 count, cx_u32 bytes));
/* For std.regex: the first place from `from` where one of `count` strings of `k` bytes in `grams`
 * starts, or `len` (CLX-297). */
CX_FN(cx_usize, cx_rx_find_grams, (const cx_u8* hay, cx_usize len, cx_usize from, const cx_u8* grams, cx_u32 count, cx_u32 k));
/* For std.regex: the first place from `from` where `k` bytes, 2 to 4, are each in the sets `tables`
 * has for them, or `len`; and whether it tests many places at once here. */
CX_FN(cx_usize, cx_rx_find_sets, (const cx_u8* hay, cx_usize len, cx_usize from, const cx_u8* tables, cx_u32 k));
CX_FN(cx_u32, cx_rx_sets_fast, (void));
/* For std.csv: the first byte from `from` that's `a`, `b` or `c`, or `len`. */
CX_FN(cx_usize, cx_bytes_find3, (const cx_u8* hay, cx_usize len, cx_usize from, cx_u8 a, cx_u8 b, cx_u8 c));
/* For std.html: the same for five bytes. */
CX_FN(cx_usize, cx_bytes_find5, (const cx_u8* hay, cx_usize len, cx_usize from, cx_u8 a, cx_u8 b, cx_u8 c, cx_u8 d, cx_u8 e));
/* For std.textwrap: the first byte from `from` that could start a line break `splitlines` sees. */
CX_FN(cx_usize, cx_bytes_find_break, (const cx_u8* hay, cx_usize len, cx_usize from));
/* For std.unicode's quick check: the first rune from `from` that isn't below `low` or, as `kinds`
 * says, a CJK ideograph (1), a Hangul syllable (2) or in Latin Extended Additional (4), or `len`. */
CX_FN(cx_usize, cx_bytes_skip_starters, (const cx_u8* hay, cx_usize len, cx_usize from, cx_u8 low, cx_u8 kinds));
/* Java's `toLowerCase(Locale.ROOT)` and `toUpperCase(Locale.ROOT)`, in calx_case.c (D117). Text
 * that doesn't change comes back without a copy when `keep` says its bytes are a literal's. */
CX_FN(cx_String, cx_case_lower, (cx_str s, cx_bool keep));
CX_FN(cx_String, cx_case_upper, (cx_str s, cx_bool keep));

/* A list of strings with a `List<String>`'s layout, as the text functions below build one. */
typedef struct {
    cx_String* ptr;
    cx_usize len;
    cx_usize cap;
} cx_StringList;
/* Text methods, in calx_text.c: `trim` (`ends` 1 for the start, 2 the end, 3 both), `replace`,
 * `repeat`, `pad_start` and `pad_end`, `split`, `split_whitespace`, `lines`, and a list's `join`.
 * `trim` and the two below give a part of the text, which the emitter copies only where it's
 * kept, as it does a slice. */
CX_FN(cx_str, cx_text_trim, (cx_str s, cx_u32 ends));
CX_FN(cx_String, cx_text_replace, (cx_str s, cx_str from, cx_str to, const char* at));
CX_FN(cx_String, cx_text_repeat, (cx_str s, cx_usize n, const char* at));
CX_FN(cx_String, cx_text_pad, (cx_str s, cx_usize width, cx_rune fill, cx_bool start, const char* at));
/* `split`, `split_whitespace` and `lines` as lists: with `view` 1, of views of the text, for a
 * list the compiler saw is only looked at while the text stays as it is (CLX-293). */
CX_FN(cx_StringList, cx_text_split, (cx_str s, cx_str sep, int view));
/* The first `n` parts `split` would give, or all of them when there are fewer, for a list a
 * program only indexes by literals, the highest `n - 1` (CLX-309). */
CX_FN(cx_StringList, cx_text_split_first, (cx_str s, cx_str sep, cx_usize n, int view));
CX_FN(cx_StringList, cx_text_split_into, (cx_str s, cx_str sep, cx_usize n, int view, cx_String* buf));
CX_FN(cx_StringList, cx_text_split_whitespace, (cx_str s, int view));
CX_FN(cx_StringList, cx_text_lines, (cx_str s, int view));
CX_FN(cx_String, cx_text_join, (const cx_String* parts, cx_usize n, cx_str sep, const char* at));
CX_FN(cx_String, cx_text_join_str, (const cx_str* parts, cx_usize n, cx_str sep, const char* at));
CX_FN(cx_bool, cx_text_words_next, (cx_str s, cx_usize* at, cx_str* part));
/* `{x:spec}`: how a value is written, as the compiler read the format (CLX-93). `align` is '<',
 * '>', '^', or 0 for the type's own; `kind` is 'x', 'X', 'o', 'b', 'e', 'E', '%', or 0. Integers,
 * text and runes are in calx_format.c, floats in calx_float.c. Signed integers in hex, octal or
 * binary come as their bits, unsigned, so they're written as Java's `toHexString` writes them. */
typedef struct {
    cx_u32 fill;
    cx_u32 width;
    cx_i32 precision; /* -1 for none */
    cx_u8 align;
    cx_u8 flags;
    cx_u8 kind;
} cx_spec;
#define CX_SPEC_PLUS 1
#define CX_SPEC_ALT 2
#define CX_SPEC_ZERO 4
#define CX_SPEC_COMMA 8
#define CX_SPEC_UNDER 16
CX_FN(void, cx_format_i64, (cx_i64 v, cx_spec s));
CX_FN(void, cx_format_u64, (cx_u64 v, cx_spec s));
CX_FN(void, cx_format_str, (cx_str v, cx_spec s));
CX_FN(void, cx_format_rune, (cx_rune v, cx_spec s));
CX_FN(void, cx_format_f64, (cx_f64 v, cx_spec s));
CX_FN(void, cx_format_f32, (cx_f32 v, cx_spec s));
/* The decimal digits of v, written backwards from `end`, two at a time; their count. */
CX_INLINE int cx_u64_text(cx_u64 v, char* end) {
    static const char pairs[201] = "00010203040506070809101112131415161718192021222324252627282930313233343536373839"
                                   "40414243444546474849505152535455565758596061626364656667686970717273747576777879"
                                   "8081828384858687888990919293949596979899";
    char* p = end;
    while (v >= 100) {
        cx_u64 q = v / 100;
        p -= 2;
        __builtin_memcpy(p, pairs + 2 * (v - q * 100), 2);
        v = q;
    }
    if (v >= 10) {
        p -= 2;
        __builtin_memcpy(p, pairs + 2 * v, 2);
    } else {
        *--p = (char)('0' + v);
    }
    return (int)(end - p);
}
/* A number, from its parts: `digits` the integer digits, which grouping and `0` apply to, and
 * `rest` what follows them. For calx_float.c. */
void cx_format_number(cx_str sign, cx_str prefix, cx_str digits, cx_str rest, cx_spec s, int group);
CX_INLINE cx_str cx_text_trim_prefix(cx_str s, cx_str p) {
    return cx_str_starts_with(s, p) ? (cx_str){s.ptr + p.len, s.len - p.len} : s;
}
CX_INLINE cx_str cx_text_trim_suffix(cx_str s, cx_str p) {
    return cx_str_ends_with(s, p) ? (cx_str){s.ptr, s.len - p.len} : s;
}

/* Direct string-append helpers for plain interpolated strings, bypassing TLS `fmt_to` and
 * `write_bytes` indirection. */
CX_INLINE void cx_string_push_u64(cx_String* s, cx_u64 v) {
    char buf[24];
    int n = cx_u64_text(v, buf + sizeof buf);
    cx_string_push_bytes(s, (const cx_u8*)(buf + sizeof buf - n), (cx_usize)n);
}
CX_INLINE void cx_string_push_i64(cx_String* s, cx_i64 v) {
    char buf[24];
    int n = cx_u64_text(v < 0 ? (cx_u64)0 - (cx_u64)v : (cx_u64)v, buf + sizeof buf);
    if (v < 0) buf[sizeof buf - ++n] = '-';
    cx_string_push_bytes(s, (const cx_u8*)(buf + sizeof buf - n), (cx_usize)n);
}
CX_INLINE void cx_string_push_bool(cx_String* s, cx_bool v) {
    cx_string_push_bytes(s, (const cx_u8*)(v ? "true" : "false"), v ? 4 : 5);
}
/* Pre-allocates an exact buffer for a fresh empty `cx_String` (`len == 0`, `cap == 0`). */
CX_INLINE void cx_string_prealloc(cx_String* s, cx_usize n) {
    if (__builtin_expect(n > 0 && n <= (1u << 20), 1)) {
        s->ptr = (cx_u8*)cx_alloc(n);
        s->cap = n;
    } else if (n > 0) {
        cx_string_reserve(s, n);
    }
}

/* MD5, SHA-1, SHA-256, SHA-512 and SHA-384 (kind 0 to 4) and HMAC-SHA256, in calx_digest.c (D118).
 * A context is CX_DIGEST_CTX bytes, with no alignment needed. `cx_digest_finish` writes the
 * digest, 16 to 64 bytes, and returns its length. */
#define CX_DIGEST_CTX 224
CX_FN(void, cx_digest_start, (cx_u8* ctx, cx_u32 kind));
CX_FN(void, cx_digest_add, (cx_u8* ctx, const cx_u8* p, cx_usize n));
CX_FN(cx_usize, cx_digest_finish, (cx_u8* ctx, cx_u8* out));
CX_FN(void, cx_digest_hmac_sha256, (const cx_u8* key, cx_usize key_len, const cx_u8* msg, cx_usize msg_len, cx_u8* out));
/* BLAKE2b, in calx_digest.c too (CLX-384): a digest of `outlen` bytes, 1 to 64, under a key of up
 * to 64 bytes, in a context of CX_DIGEST_CTX bytes. */
CX_FN(void, cx_digest_blake2b_start, (cx_u8* ctx, cx_usize outlen, const cx_u8* key, cx_usize keylen));
CX_FN(void, cx_digest_blake2b_add, (cx_u8* ctx, const cx_u8* p, cx_usize n));
CX_FN(cx_usize, cx_digest_blake2b_finish, (cx_u8* ctx, cx_u8* out));
/* BLAKE2s, in calx_digest.c too (CLX-411): a digest of `outlen` bytes, 1 to 32, under a key of up
 * to 32 bytes, in a context of CX_DIGEST_CTX bytes. */
CX_FN(void, cx_digest_blake2s_start, (cx_u8* ctx, cx_usize outlen, const cx_u8* key, cx_usize keylen));
CX_FN(void, cx_digest_blake2s_add, (cx_u8* ctx, const cx_u8* p, cx_usize n));
CX_FN(cx_usize, cx_digest_blake2s_finish, (cx_u8* ctx, cx_u8* out));

/* argon2d, argon2i and argon2id (type 0, 1 and 2), version 0x13, in calx_argon2.c (CLX-384).
 * Writes `outlen` bytes of tag, and returns false if the parameters are out of RFC 9106's range
 * or the memory couldn't be had. */
CX_FN(cx_bool, cx_argon2_hash, (cx_u32 type, cx_u32 memory, cx_u32 passes, cx_u32 lanes, const cx_u8* pwd, cx_usize pwdlen,
                                const cx_u8* salt, cx_usize saltlen, const cx_u8* secret, cx_usize secretlen, const cx_u8* ad,
                                cx_usize adlen, cx_u8* out, cx_usize outlen));

/* Ed25519, RFC 8032, in calx_ed25519.c (CLX-379). A private key is its 32-byte seed, a public key
 * 32 bytes, a signature 64. `cx_ed25519_check` says whether 32 bytes are a public key: a point
 * on the curve in its one encoding. */
CX_FN(void, cx_ed25519_public, (const cx_u8* seed, cx_u8* out));
CX_FN(void, cx_ed25519_sign, (const cx_u8* seed, const cx_u8* pub, const cx_u8* msg, cx_usize len, cx_u8* out));
CX_FN(cx_bool, cx_ed25519_check, (const cx_u8* pub));
CX_FN(cx_bool, cx_ed25519_verify, (const cx_u8* pub, const cx_u8* msg, cx_usize len, const cx_u8* sig));

/* X25519, RFC 7748, in calx_ed25519.c too (CLX-411). Keys and points are 32 bytes. `cx_x25519`
 * writes the scalar times the point u, the shared secret, and says whether it isn't all zeros, as
 * it is for a point of small order. `cx_x25519_public` writes the scalar times the base point 9. */
CX_FN(cx_bool, cx_x25519, (const cx_u8* scalar, const cx_u8* u, cx_u8* out));
CX_FN(void, cx_x25519_public, (const cx_u8* scalar, cx_u8* out));

/* ECDSA over P-256 with SHA-256, ES256, in calx_p256.c (CLX-406). Numbers are 32 bytes,
 * big-endian. A private key is its scalar d, which `cx_p256_scalar_check` says is from 1 to
 * n - 1, a public key x then y, 64 bytes, which `cx_p256_check` says is a point on the curve, and
 * a signature r then s, 64 bytes. `cx_p256_sign` takes RFC 6979's nonce, so it's the same each
 * time for the same key and message. `cx_p256_decompress` gives the y with x and y's parity,
 * false if no point has that x. */
CX_FN(cx_bool, cx_p256_scalar_check, (const cx_u8* d));
CX_FN(void, cx_p256_public, (const cx_u8* d, cx_u8* out));
CX_FN(cx_bool, cx_p256_check, (const cx_u8* xy));
CX_FN(cx_bool, cx_p256_decompress, (const cx_u8* x, cx_bool odd, cx_u8* y_out));
CX_FN(void, cx_p256_sign, (const cx_u8* d, const cx_u8* msg, cx_usize len, cx_u8* out));
CX_FN(cx_bool, cx_p256_verify, (const cx_u8* xy, const cx_u8* msg, cx_usize len, const cx_u8* sig));
/* ECDH (CLX-374): x of [d]Q, 32 bytes, or false if Q, x then y, isn't on the curve. */
CX_FN(cx_bool, cx_p256_ecdh, (const cx_u8* d, const cx_u8* xy, cx_u8* out));

/* Authenticated encryption, in calx_aead.c (CLX-397). ChaCha20-Poly1305 takes a 32-byte key and a
 * 12-byte nonce, or a 24-byte one for XChaCha20-Poly1305. AES-GCM's context, CX_GCM_CTX bytes with
 * no alignment needed, is made from a key of 16, 24 or 32 bytes, and takes an IV of any length.
 * Sealing writes `n` bytes of ciphertext then the 16-byte tag. Opening takes the ciphertext and
 * tag, `n` bytes, and writes `n - 16` bytes of plaintext only if the tag matches. */
#define CX_GCM_CTX 400
CX_FN(void, cx_aead_chacha_seal, (const cx_u8* key, const cx_u8* nonce, cx_usize nonce_len, const cx_u8* pt, cx_usize n,
                                  const cx_u8* aad, cx_usize alen, cx_u8* out));
CX_FN(cx_bool, cx_aead_chacha_open, (const cx_u8* key, const cx_u8* nonce, cx_usize nonce_len, const cx_u8* sealed, cx_usize n,
                                     const cx_u8* aad, cx_usize alen, cx_u8* out));
CX_FN(void, cx_gcm_start, (cx_u8* ctx, const cx_u8* key, cx_usize len));
CX_FN(void, cx_gcm_seal, (const cx_u8* ctx, const cx_u8* iv, cx_usize ivlen, const cx_u8* pt, cx_usize n, const cx_u8* aad,
                          cx_usize alen, cx_u8* out));
CX_FN(cx_bool, cx_gcm_open, (const cx_u8* ctx, const cx_u8* iv, cx_usize ivlen, const cx_u8* sealed, cx_usize n,
                             const cx_u8* aad, cx_usize alen, cx_u8* out));
/* The same with the tag cut to `taglen` bytes, 4 to 16, after the ciphertext (CLX-576). */
CX_FN(cx_bool, cx_gcm_open_short, (const cx_u8* ctx, const cx_u8* iv, cx_usize ivlen, const cx_u8* sealed, cx_usize n,
                                   cx_usize taglen, const cx_u8* aad, cx_usize alen, cx_u8* out));

/* Random bytes from the system, AES-128-CFB8 and RSA, in calx_crypto.c (D118). The contexts are
 * CX_CFB8_CTX, CX_RSA_CTX and CX_RSA_PUBLIC_CTX bytes, with no alignment needed. */
#define CX_CFB8_CTX 208
#define CX_RSA_CTX 2320
#define CX_RSA_PUBLIC_CTX 1568
CX_FN(void, cx_crypto_random, (cx_u8* p, cx_usize n));
CX_FN(void, cx_cfb8_start, (cx_u8* ctx, const cx_u8* key, const cx_u8* iv));
CX_FN(void, cx_cfb8_encrypt, (cx_u8* ctx, cx_u8* p, cx_usize n));
CX_FN(void, cx_cfb8_decrypt, (cx_u8* ctx, cx_u8* p, cx_usize n));
CX_FN(void, cx_cfb8_state, (const cx_u8* ctx, cx_u8* out));
CX_FN(cx_bool, cx_rsa_generate, (cx_u8* ctx, cx_u32 bits));
CX_FN(cx_usize, cx_rsa_primes, (const cx_u8* ctx, cx_u8* out));
CX_FN(cx_bool, cx_rsa_from_primes, (cx_u8* ctx, const cx_u8* in, cx_usize len));
CX_FN(cx_bool, cx_rsa_from_parts, (cx_u8* ctx, const cx_u8* in, const cx_usize* lens));
CX_FN(cx_usize, cx_rsa_public_der, (const cx_u8* ctx, cx_u8* out));
CX_FN(cx_bool, cx_rsa_encrypt, (const cx_u8* ctx, const cx_u8* msg, cx_usize len, cx_u8* out));
CX_FN(cx_bool, cx_rsa_private_op, (const cx_u8* ctx, const cx_u8* in, cx_usize len, cx_u8* out));
CX_FN(cx_bool, cx_rsa_public_setup, (cx_u8* ctx, const cx_u8* mod, cx_usize len, const cx_u8* e, cx_usize elen));
CX_FN(cx_bool, cx_rsa_public_op, (const cx_u8* ctx, const cx_u8* in, cx_u8* out));
CX_FN(cx_i64, cx_rsa_decrypt, (const cx_u8* ctx, const cx_u8* in, cx_usize len, cx_u8* out));
CX_FN(cx_usize, cx_rsa_size, (const cx_u8* ctx));

/* zlib, gzip and raw deflate (format 0, 1 and 2), in calx_zlib.c (D118). An inflate context is
 * CX_INFLATE_CTX bytes, aligned as cx_alloc aligns. `cx_inflate` returns 0 at the stream's end, 1
 * when it needs more room, 2 when it stopped at the end of the last room, and -1, -2, -3 or -4
 * for a stream that's corrupt, cut off, fails its checksum, or needs a preset dictionary. */
#define CX_INFLATE_CTX 31232
CX_FN(cx_u32, cx_zlib_crc32, (cx_u32 crc, const cx_u8* p, cx_usize n));
CX_FN(cx_u32, cx_zlib_adler32, (cx_u32 adler, const cx_u8* p, cx_usize n));
CX_FN(void, cx_inflate_start, (cx_u8* ctx, cx_u32 format, cx_usize start));
CX_FN(cx_i32, cx_inflate, (cx_u8* ctx, const cx_u8* in, cx_usize n, cx_u8* out, cx_usize end, cx_bool final));
CX_FN(cx_usize, cx_inflate_len, (const cx_u8* ctx));
CX_FN(cx_usize, cx_inflate_used, (const cx_u8* ctx));
CX_FN(cx_usize, cx_deflate_bound, (cx_usize n, cx_u32 format));
CX_FN(cx_usize, cx_deflate, (const cx_u8* in, cx_usize n, cx_u32 format, cx_u32 level, cx_u8* out));

/* TCP sockets driven by events, in calx_net.c, behind std.net (D92). A `Net` is a handle, and
 * so is each connection in it. */
CX_FN(cx_u64, cx_net_open, (void));
CX_FN(cx_i32, cx_net_listen, (cx_u64 h, const cx_u8* host, cx_usize len, cx_u16 port));
CX_FN(cx_u32, cx_net_connect, (cx_u64 h, const cx_u8* host, cx_usize len, cx_u16 port));
CX_FN(cx_i32, cx_net_listen_local, (cx_u64 h, const cx_u8* name, cx_usize len, const cx_u8* allow, cx_usize allow_len));
CX_FN(cx_u32, cx_net_connect_local, (cx_u64 h, const cx_u8* name, cx_usize len));
CX_FN(cx_usize, cx_net_poll, (cx_u64 h, cx_i64 timeout_ms));
CX_FN(void, cx_net_pump, (cx_u64 h));
CX_FN(cx_u32, cx_net_event_kind, (cx_u64 h, cx_usize i));
CX_FN(cx_u32, cx_net_event_conn, (cx_u64 h, cx_usize i));
CX_FN(cx_usize, cx_net_available, (cx_u64 h, cx_u32 id));
CX_FN(cx_usize, cx_net_read, (cx_u64 h, cx_u32 id, cx_u8* to, cx_usize max));
CX_FN(void, cx_net_send, (cx_u64 h, cx_u32 id, const cx_u8* p, cx_usize len));
CX_FN(cx_usize, cx_net_queued, (cx_u64 h, cx_u32 id));
CX_FN(cx_bool, cx_net_unread, (cx_u64 h, cx_u32 id));
CX_FN(cx_i64, cx_net_delivered, (cx_u64 h, cx_u32 id));
CX_FN(cx_bool, cx_net_send_file, (cx_u64 h, cx_u32 id, cx_i64 file, cx_u64 at, cx_u64 len));
CX_FN(void, cx_net_close, (cx_u64 h, cx_u32 id, cx_i64 linger_ms));
CX_FN(void, cx_net_abort, (cx_u64 h, cx_u32 id));
CX_FN(void, cx_net_flush, (cx_u64 h));
CX_FN(cx_bool, cx_net_waker, (cx_u64 h));
CX_FN(void, cx_net_wake, (cx_u64 h));
CX_FN(cx_bool, cx_net_wake_on_signal, (cx_u64 h));
/* How the runtime's other parts wake a poller, for a WebSocket, a request or a child that wakes
 * one when something comes (CLX-440). `cx_net_hooks` gives the address of these, which std hands
 * to `cx_http_ws_wake_on`, `cx_http_wake_on` and `cx_proc_wake_on` with the poller, so those parts
 * never call calx_net.c's functions themselves and link without it. `wake` is `cx_net_wake`.
 * `watch`, on Linux and macOS, adds `fd` to the poller's epoll or kqueue, so the poll reports
 * `Woken` each time it becomes readable (`what` 0) or writable (1), or takes it out again (2);
 * 1 if it could. A closed `fd` leaves by itself. */
typedef struct {
    void (*wake)(cx_u64 net);
    cx_bool (*watch)(cx_u64 net, int fd, int what);
} cx_net_hooks_t;
CX_FN(cx_usize, cx_net_hooks, (void));
/* TLS on a connection (CLX-374). A certificate from `cx_tls_cert_new`, in calx_tls.c, starts with
 * a pointer to these, which calx_net.c drives each TLS connection through, so a program with
 * sockets and no TLS links none of calx_tls.c. Bytes are kept as calx_net.c keeps them: the live
 * ones are [at, len), and what's added goes at len. `open` starts a server's side of a connection,
 * offering the ALPN protocols `alpn`, in ALPN's list form. `input` takes bytes from the socket,
 * puts the application data in them onto `plain` and what TLS answers onto `wire`, and returns
 * CX_TLS_GO, CX_TLS_END once the client has closed with close_notify, or CX_TLS_FAIL once the
 * connection has failed, with the alert for the client on `wire`. After CX_TLS_END, `ready` still
 * says whether the server may send, which it may once the handshake is done. `seal` puts application data
 * onto `wire` as records, once `ready` says the handshake is done, and `close` puts close_notify
 * there. `protocol` gives the ALPN protocol chosen, or 0 bytes. */
typedef struct {
    cx_u8* p;
    cx_usize len, cap, at;
} cx_tls_buf;
enum { CX_TLS_GO, CX_TLS_END, CX_TLS_FAIL };
typedef struct {
    void* (*open)(void* cert, const cx_u8* alpn, cx_usize alpn_len);
    cx_i32 (*input)(void* conn, const cx_u8* p, cx_usize n, cx_tls_buf* plain, cx_tls_buf* wire);
    void (*seal)(void* conn, const cx_u8* p, cx_usize n, cx_tls_buf* wire);
    void (*close)(void* conn, cx_tls_buf* wire);
    cx_bool (*ready)(void* conn);
    cx_usize (*protocol)(void* conn, const cx_u8** name);
    void (*free)(void* conn);
} cx_tls_ops_t;
/* A certificate chain, each certificate in DER after its length in 3 bytes, as TLS lists them,
 * and the first one's private key of the kind `kind`: 1 for a P-256 key's private number, 32
 * bytes, 2 for an RSA key pair's context, CX_RSA_CTX bytes, of 2048 to 4096 bits, and 3 for an
 * Ed25519 key's seed, 32 bytes (CLX-554). 0 if the key isn't that certificate's. It's kept until
 * the program ends. */
CX_FN(cx_u64, cx_tls_cert_new, (const cx_u8* chain, cx_usize len, cx_u32 kind, const cx_u8* key, cx_usize key_len));
/* Zeroes `n` bytes at `p`, a secret's copy that its owner is done with, in a way the compiler keeps. */
CX_FN(void, cx_tls_wipe, (const cx_u8* p, cx_usize n));
CX_FN(cx_i32, cx_net_listen_tls, (cx_u64 h, const cx_u8* host, cx_usize len, cx_u16 port, cx_u64 cert, const cx_u8* alpn, cx_usize alpn_len));
CX_FN(cx_bool, cx_net_start_tls, (cx_u64 h, cx_u32 id, cx_u64 cert, const cx_u8* alpn, cx_usize alpn_len));
CX_FN(cx_usize, cx_net_tls_protocol, (cx_u64 h, cx_u32 id, cx_u8* out));
CX_FN(cx_bool, cx_net_signalled, (cx_u64 h));
CX_FN(cx_u32, cx_net_number, (cx_u64 h));
CX_FN(cx_bool, cx_net_drain, (cx_u64 h, cx_i64 timeout_ms));
CX_FN(cx_u32, cx_net_peer, (cx_u64 h, cx_u32 id, cx_u8* out));
CX_FN(cx_i32, cx_net_local_peer, (cx_u64 h, cx_u32 id, cx_u32* process));
CX_FN(cx_u32, cx_net_error_kind, (void));
CX_FN(cx_i32, cx_net_error_code, (void));
/* UDP sockets in the same `Net` (CLX-412), the machine's interfaces and its name. */
CX_FN(cx_u32, cx_net_udp_open, (cx_u64 h, const cx_u8* host, cx_usize len, cx_u16 port, cx_bool reuse));
CX_FN(cx_u16, cx_net_udp_port, (cx_u64 h, cx_u32 id));
CX_FN(cx_i32, cx_net_udp_send, (cx_u64 h, cx_u32 id, const cx_u8* p, cx_usize len, const cx_u8* to, cx_u32 family));
CX_FN(cx_i64, cx_net_udp_size, (cx_u64 h, cx_u32 id));
CX_FN(cx_u32, cx_net_udp_take, (cx_u64 h, cx_u32 id, cx_u8* to, cx_u8* from));
CX_FN(cx_bool, cx_net_udp_join, (cx_u64 h, cx_u32 id, const cx_u8* group, cx_u32 family, cx_u32 index, cx_bool leave));
CX_FN(cx_bool, cx_net_udp_option, (cx_u64 h, cx_u32 id, cx_u32 which, cx_u32 value));
CX_FN(void, cx_net_udp_close, (cx_u64 h, cx_u32 id));
CX_FN(cx_i64, cx_net_interfaces, (void));
CX_FN(void, cx_net_interfaces_copy, (cx_u8* to));
CX_FN(cx_usize, cx_net_host_name, (cx_u8* to, cx_usize cap));
CX_FN(cx_i64, cx_net_resolve, (const cx_u8* host, cx_usize len));
CX_FN(void, cx_net_resolve_copy, (cx_u8* to));
/* Sockets handed to another process, on Linux and macOS (CLX-527). */
CX_FN(cx_i64, cx_net_socket, (cx_u64 h, cx_u32 id));
CX_FN(cx_i64, cx_net_listen_socket, (cx_u64 h, cx_u16 port));
CX_FN(cx_u32, cx_net_adopt, (cx_u64 h, cx_i64 fd));
CX_FN(cx_i32, cx_net_adopt_listener, (cx_u64 h, cx_i64 fd));
CX_FN(cx_u32, cx_net_pair, (cx_u64 h, cx_i64* other));
CX_FN(cx_bool, cx_net_stop_listening, (cx_u64 h, cx_u16 port));
CX_FN(void, cx_net_close_socket, (cx_i64 fd));
/* A connection's socket out of its poller, for std.net.tls to go on with. */
CX_FN(cx_i64, cx_net_let_go, (cx_u64 h, cx_u32 id));
/* What a connection hasn't sent, listeners paused, and a poller freed (CLX-528). */
CX_FN(cx_usize, cx_net_unsent, (cx_u64 h, cx_u32 id));
CX_FN(void, cx_net_unsent_copy, (cx_u8* to));
CX_FN(cx_bool, cx_net_pause_listening, (cx_u64 h, cx_u16 port));
CX_FN(cx_bool, cx_net_resume_listening, (cx_u64 h, cx_u16 port));
CX_FN(void, cx_net_release, (cx_u64 h));

/* HTTP and HTTPS requests, in calx_http.c (D118): each on a thread of its own on Windows, and
 * together on one on Linux and macOS. A request is a handle that's never 0. `version` is the HTTP
 * it asks for, as std.http's Version numbers it. `cx_http_done` and `cx_http_wait` give -1 for
 * one that was freed, and `cx_http_wait` gives what went wrong as std.http's Error numbers it, or
 * 0. The getters are for a request that was waited for. `method` is any token, and every method
 * but GET and HEAD sends the body (CLX-353). It follows up to `follow` redirects, and with 0 none,
 * so the response is the redirect (CLX-512). `connect_ms` limits the connection, TCP and TLS, and
 * `read_ms` each wait for something to come once it's made, 0 for no limit (CLX-502). With
 * `public_only`, every connection it makes must be to an address `cx_http_public` takes, and one
 * that isn't fails it with error 3, Connect; where the system's client can't check, it fails with
 * error 8, Unavailable (CLX-694). `trust` is the certificates it trusts in place of the system's,
 * each in DER after its length in 3 bytes, or empty for the system's; where the client can't take
 * them, it fails with error 8 (CLX-707). */
CX_FN(cx_u64, cx_http_start, (const cx_u8* method, cx_usize method_len, const cx_u8* url, cx_usize url_len, const cx_u8* head,
                              cx_usize head_len, const cx_u8* body, cx_usize body_len, cx_u32 timeout_ms, cx_usize limit, cx_u32 version,
                              cx_u32 follow, cx_u32 connect_ms, cx_u32 read_ms, cx_u32 public_only, const cx_u8* trust,
                              cx_usize trust_len));
/* A GET whose body goes to the file at `path` as it comes, for a 200 or a 206, and with `resume`
 * from where the file ends, asked for with Range (CLX-356). A file that can't be written fails it
 * with error 11 and the system's code. */
CX_FN(cx_u64, cx_http_download, (const cx_u8* url, cx_usize url_len, const cx_u8* head, cx_usize head_len, const cx_u8* path,
                                 cx_usize path_len, cx_u32 resume, cx_u32 timeout_ms, cx_u32 version, cx_u32 follow, cx_u32 connect_ms,
                                 cx_u32 read_ms, cx_u32 public_only, const cx_u8* trust, cx_usize trust_len));
/* A request with `method` whose body is the file at `path`, read as it's sent, with the file's
 * length as its Content-Length (CLX-546). A file that can't be read fails it with error 11 and the
 * system's code before anything is sent. */
CX_FN(cx_u64, cx_http_upload, (const cx_u8* method, cx_usize method_len, const cx_u8* url, cx_usize url_len, const cx_u8* head,
                               cx_usize head_len, const cx_u8* path, cx_usize path_len, cx_u32 timeout_ms, cx_usize limit, cx_u32 version,
                               cx_u32 follow, cx_u32 connect_ms, cx_u32 read_ms, cx_u32 public_only, const cx_u8* trust,
                               cx_usize trust_len));
/* 1 if a request with `public_only` may connect to the address, `family` 4 with its 4 bytes or 6
 * with its 16, in network order, and 0 if it's loopback, private, link-local or in another of
 * IANA's special-purpose ranges (CLX-694). */
CX_FN(cx_u32, cx_http_public, (cx_u32 family, const cx_u8* bytes));
/* The HTTP the response came in: 10, 11 or 20. */
CX_FN(cx_u32, cx_http_version, (cx_u64 h));
/* Its times in nanoseconds, resolve, connect, TLS, first byte and total, then 1 if it went over a
 * connection that was open already, into `out`, 6 of them. */
CX_FN(void, cx_http_times, (cx_u64 h, cx_u64* out));
CX_FN(cx_i32, cx_http_done, (cx_u64 h));
CX_FN(cx_i32, cx_http_wait, (cx_u64 h));
CX_FN(cx_i32, cx_http_code, (cx_u64 h));
CX_FN(cx_u32, cx_http_status, (cx_u64 h));
CX_FN(cx_usize, cx_http_head_len, (cx_u64 h));
CX_FN(void, cx_http_head, (cx_u64 h, cx_u8* out));
CX_FN(cx_usize, cx_http_body_len, (cx_u64 h));
CX_FN(void, cx_http_body, (cx_u64 h, cx_u8* out));
/* The status line's reason phrase, in UTF-8, empty for HTTP/2 (CLX-502). */
CX_FN(cx_usize, cx_http_reason_len, (cx_u64 h));
CX_FN(void, cx_http_reason, (cx_u64 h, cx_u8* out));
CX_FN(void, cx_http_free, (cx_u64 h));
/* How much of the body has come, and its Content-Length plus 1 or 0, while the request runs, for a
 * progress bar. */
CX_FN(cx_u64, cx_http_received, (cx_u64 h));
CX_FN(cx_u64, cx_http_expected, (cx_u64 h));
/* Wakes the poller `net`, through the hooks `cx_net_hooks` gave, once the request has finished, or
 * at once if it has (CLX-440). A request that was freed is left alone. */
CX_FN(void, cx_http_wake_on, (cx_u64 h, cx_usize hooks, cx_u64 net));
/* Streams, whose body is read as it comes (CLX-459): `cx_http_open` starts one as `cx_http_start`
 * does, its timeout for the headers alone. `cx_http_stream_head` waits for its headers, which the
 * getters then give, and gives 0 or what went wrong. `cx_http_stream_read` takes what has come of
 * the body into `cx_http_taken`, waiting up to `timeout_ms`, or forever if it's negative: 1 if it
 * took some, 0 if none came in the time, 2 once the body has ended, or an error negated.
 * `cx_http_stream_close` closes one and frees it; it's the only way a stream is freed. */
CX_FN(cx_u64, cx_http_open, (const cx_u8* method, cx_usize method_len, const cx_u8* url, cx_usize url_len, const cx_u8* head,
                             cx_usize head_len, const cx_u8* body, cx_usize body_len, cx_u32 timeout_ms, cx_u32 version, cx_u32 follow,
                             cx_u32 connect_ms, const cx_u8* trust, cx_usize trust_len));
CX_FN(cx_i32, cx_http_stream_head, (cx_u64 h));
CX_FN(cx_i32, cx_http_stream_read, (cx_u64 h, cx_i64 timeout_ms));
CX_FN(cx_bool, cx_http_stream_ready, (cx_u64 h));
CX_FN(cx_usize, cx_http_taken_len, (cx_u64 h));
CX_FN(void, cx_http_taken, (cx_u64 h, cx_u8* out));
CX_FN(void, cx_http_stream_close, (cx_u64 h));
/* WebSockets, behind std.http.websocket (CLX-320), in calx_http.c: a connection on a thread of its
 * own, its messages taken from a queue. `cx_http_ws_receive` gives a message's opcode, 1 for text
 * and 2 for binary, with its bytes for `cx_http_ws_taken`; 0 if none came in the time; or what the
 * connection ended with, negated. `which` is 0 for the close's reason and 1 for the protocol. With a
 * ping interval it pings a quiet server and ends if it stays quiet (CLX-395), and
 * `cx_http_ws_idle_ms` gives how long it has been quiet. `cx_http_ws_wake`, from any thread, makes
 * the receive waiting, or the next, give 0 once the queue is empty (CLX-437); a handle let go is
 * left alone. */
CX_FN(void, cx_http_ws_wake, (cx_u64 h));
/* Wakes the poller `net`, through the hooks `cx_net_hooks` gave, each time a message is queued and
 * as the connection opens or ends, and at once if a message is queued or it has ended (CLX-440). A
 * handle let go is left alone. */
CX_FN(void, cx_http_ws_wake_on, (cx_u64 h, cx_usize hooks, cx_u64 net));
CX_FN(cx_u64, cx_http_ws_open, (const cx_u8* url, cx_usize url_len, const cx_u8* head, cx_usize head_len, cx_u32 timeout_ms, cx_usize limit,
                                cx_u32 ping_interval_ms, cx_u32 ping_timeout_ms));
CX_FN(cx_i32, cx_http_ws_state, (cx_u64 h));
CX_FN(cx_i32, cx_http_ws_wait_open, (cx_u64 h));
CX_FN(cx_u64, cx_http_ws_idle_ms, (cx_u64 h));
CX_FN(cx_i32, cx_http_ws_send, (cx_u64 h, cx_u32 op, const cx_u8* p, cx_usize n));
CX_FN(cx_i32, cx_http_ws_receive, (cx_u64 h, cx_u32 timeout_ms));
CX_FN(cx_usize, cx_http_ws_taken_len, (cx_u64 h));
CX_FN(void, cx_http_ws_taken, (cx_u64 h, cx_u8* out));
CX_FN(cx_i32, cx_http_ws_code, (cx_u64 h));
CX_FN(cx_usize, cx_http_ws_text_len, (cx_u64 h, cx_u32 which));
CX_FN(void, cx_http_ws_text, (cx_u64 h, cx_u32 which, cx_u8* out));
CX_FN(void, cx_http_ws_close, (cx_u64 h, cx_u32 code, const cx_u8* reason, cx_usize reason_len));
/* A client's side of TLS for any protocol, behind std.net.tls (CLX-556), in calx_http.c: a
 * WebSocket's connection without the WebSocket, so the calls above wait for it, take what came,
 * wake it and close it, and `cx_http_ws_text` gives the server's certificates for 2, each in DER
 * after its length in 3 bytes. `trust` has certificates in that form, or none for the system's.
 * `cx_http_tls_send` gives 0, or what the connection ended with, and `cx_http_tls_agreed` TLS's
 * number for the version for 0 and for the cipher for 1. */
CX_FN(cx_u64, cx_http_tls_open, (const cx_u8* host, cx_usize host_len, cx_u32 port, cx_u32 timeout_ms, const cx_u8* trust, cx_usize trust_len, cx_bool judge));
CX_FN(cx_u64, cx_http_tls_start, (cx_i64 socket, const cx_u8* host, cx_usize host_len, cx_u32 timeout_ms, const cx_u8* trust, cx_usize trust_len, cx_bool judge));
CX_FN(cx_bool, cx_http_tls_asking, (cx_u64 h, cx_bool wait));
CX_FN(void, cx_http_tls_accept, (cx_u64 h));
CX_FN(cx_i32, cx_http_tls_send, (cx_u64 h, const cx_u8* p, cx_usize n));
CX_FN(cx_usize, cx_http_tls_unsent, (cx_u64 h));
CX_FN(cx_u32, cx_http_tls_agreed, (cx_u64 h, cx_u32 which));

/* The system's credential store, behind std.keyring (CLX-380), in calx_keyring.c: Credential
 * Manager, the Keychain, or the Secret Service through libsecret. Each call gives std.keyring's
 * Error number or 0, and leaves the secret it read, or the words for what went wrong, for
 * `cx_keyring_result_len` and `cx_keyring_result_copy`, which wipes it, and the system's code for
 * `cx_keyring_error_code`, per thread. `text` keeps a secret as the system's tools keep text:
 * UTF-16 on Windows. `group` (empty for the program's own) and `access` are the Keychain's (CLX-439):
 * the access group the item is in, and when it can be read, `CX_KEYRING_ACCESS_*`, with
 * `CX_KEYRING_THIS_DEVICE` added for one kept out of backups. The other stores take no notice of them. */
enum { CX_KEYRING_ACCESS_DEFAULT = 0, CX_KEYRING_ACCESS_WHEN_UNLOCKED = 1, CX_KEYRING_ACCESS_AFTER_FIRST_UNLOCK = 2,
       CX_KEYRING_THIS_DEVICE = 0x10 };
CX_FN(cx_i32, cx_keyring_set, (const cx_u8* service, cx_usize service_len, const cx_u8* account, cx_usize account_len,
                               const cx_u8* secret, cx_usize secret_len, cx_u32 text, const cx_u8* group, cx_usize group_len,
                               cx_u32 access));
CX_FN(cx_i32, cx_keyring_get, (const cx_u8* service, cx_usize service_len, const cx_u8* account, cx_usize account_len, cx_u32 text,
                               const cx_u8* group, cx_usize group_len, cx_u32 access));
CX_FN(cx_i32, cx_keyring_delete, (const cx_u8* service, cx_usize service_len, const cx_u8* account, cx_usize account_len,
                                  const cx_u8* group, cx_usize group_len, cx_u32 access));
CX_FN(cx_usize, cx_keyring_result_len, (void));
CX_FN(void, cx_keyring_result_copy, (cx_u8* out));
CX_FN(cx_i32, cx_keyring_error_code, (void));

/* LZ4 as lz4-java's block streams write it, in calx_lz4.c (D118). `cx_lz4_decode` carries on from
 * `state`, four numbers: where the next header is, the output's length, what the rest decompresses
 * to, and the length lz4-java's buffer would have, 21 to start. It
 * gives 0 at the stream's end, 1 when it needs more room, 2 when it stopped at the end of the last
 * room, and -1, -2 or -3 for a stream that's corrupt, cut off, or fails a checksum. */
CX_FN(cx_u32, cx_lz4_xxh32, (const cx_u8* p, cx_usize n, cx_u32 seed));
CX_FN(cx_usize, cx_lz4_bound, (cx_usize n));
CX_FN(cx_usize, cx_lz4_compress, (const cx_u8* in, cx_usize n, cx_u8* out));
CX_FN(cx_i32, cx_lz4_decode, (const cx_u8* in, cx_usize n, cx_usize* state, cx_u8* out, cx_usize end, cx_bool last));

/* The pixel work of std.image.jpeg's encoder, in calx_jpeg.c (CLX-148). `cx_jpg_divisors` turns 64
 * quantizers (1 to 255, row order) into the 192 values the DCT divides by. `cx_jpg_fdct2` puts
 * the blocks of 8 by 8 samples at a and b, rows `stride` bytes apart, through the DCT and divides
 * them by q, into oa and ob in row order, and gives each one's nonzero AC coefficients as bits in
 * zigzag order in masks; `cx_jpg_fdct1` does one block and gives its mask. `cx_jpg_ycc` turns n
 * RGB pixels into Y, Cb and Cr. `cx_jpg_down22` averages 2n samples of two rows into n, and
 * `cx_jpg_down21` 2n of one. `cx_jpg_huff` Huffman-codes `mcus` MCUs of blocks, each `luma` luma
 * blocks and then a block of each other component, onto out from len, which has 512 bytes a
 * block to spare, and gives the new length. Its tables are the luma and chroma ones, 1024 numbers
 * each: the DC codes, their lengths, the AC codes and theirs. st carries the bits not yet
 * written, their count and the three DC predictions from call to call; `cx_jpg_huff_end` pads
 * and writes the last of them. For a progressive JPEG (CLX-213), `cx_jpg_pack` puts n blocks'
 * DCs into dc and their nonzero AC coefficients, by their masks, into vals from offs[i], and gives
 * how many; `cx_jpg_scan` codes one scan of the blocks order[0..n) so packed, comp[i] each one's
 * component, spectral band ss to se and successive approximation ah, al. With gather it counts
 * the codes into counts, 256 a table, and otherwise writes the scan from out + len with tabs'
 * codes, padded and stuffed. */
CX_FN(void, cx_jpg_divisors, (const cx_u16* table, cx_u16* q));
CX_FN(void, cx_jpg_fdct2, (const cx_u8* a, const cx_u8* b, cx_usize stride, const cx_u16* q, cx_i16* oa, cx_i16* ob, cx_u64* masks));
CX_FN(cx_u64, cx_jpg_fdct1, (const cx_u8* a, cx_usize stride, const cx_u16* q, cx_i16* oa));
CX_FN(void, cx_jpg_ycc, (const cx_u8* rgb, cx_usize n, cx_u8* y, cx_u8* cb, cx_u8* cr));
CX_FN(void, cx_jpg_down22, (const cx_u8* r0, const cx_u8* r1, cx_usize n, cx_u8* out));
CX_FN(void, cx_jpg_down21, (const cx_u8* r0, cx_usize n, cx_u8* out));
CX_FN(cx_usize, cx_jpg_huff, (cx_u8* out, cx_usize len, cx_u64* st, const cx_u32* tabs, const cx_i16* coefs, const cx_u64* masks, cx_usize mcus, cx_usize luma, cx_usize ncomp));
CX_FN(cx_usize, cx_jpg_huff_end, (cx_u8* out, cx_usize len, cx_u64* st));
CX_FN(cx_usize, cx_jpg_pack, (const cx_i16* coefs, const cx_u64* masks, cx_usize n, cx_i16* dc, cx_i16* vals, cx_u32* offs));
CX_FN(cx_usize, cx_jpg_scan, (cx_u8* out, cx_usize len, cx_u32 gather, cx_u64* counts, const cx_u32* tabs, const cx_i16* dc, const cx_i16* vals,
                              const cx_u32* offs, const cx_u64* masks, const cx_u32* order, const cx_u8* comp, cx_usize n, cx_u32 ss, cx_u32 se,
                              cx_u32 ah, cx_u32 al));

/* std.log's shared settings, in calx_log.c (CLX-172): the root logger's level, format, date format
 * and log file, which the whole program shares, as Python's logging module's root logger. */
CX_FN(cx_i32, cx_log_config, (cx_i32 level, const cx_u8* format, cx_usize format_len, const cx_u8* datefmt, cx_usize datefmt_len,
                              const cx_u8* path, cx_usize path_len, cx_bool append));
CX_FN(cx_bool, cx_log_ready, (void));
CX_FN(cx_i32, cx_log_level, (void));
CX_FN(void, cx_log_set_level, (cx_i32 level));
CX_FN(cx_usize, cx_log_text, (cx_u32 which, cx_u8* out, cx_usize cap));
CX_FN(cx_bool, cx_log_to_file, (void));
CX_FN(void, cx_log_write, (const cx_u8* p, cx_usize n));
CX_FN(cx_i64, cx_log_start_ms, (cx_i64 now));
CX_FN(cx_u32, cx_log_pid, (void));

/* LZMA and LZMA2, the xz branch filters and CRC-64, in calx_xz.c, behind std.xz (CLX-173). A
 * decoder's context is CX_XZ_CTX bytes, aligned as cx_alloc aligns. The decoders write no further
 * than `cap`, give 0 at the end, 1 when they need more room, -1 for corrupt data, and -2 when the
 * data ends early, and carry on from where they stopped when called again with more room.
 * `cx_xz_len` is how far the output got, and `cx_xz_used` how many bytes of the input were taken.
 *
 * `cx_xz_lzma2_size` reads an LZMA2 stream's chunk headers for the size of what it decodes to, and
 * where it ends, into info[0] and info[1]. `cx_xz_lzma2_start` sets an LZMA2 decoder up with the
 * dictionary size its filter's properties give, to write from out[start], and
 * `cx_xz_lzma1_start` sets a .lzma file's decoder up from its header. */
#define CX_XZ_CTX 28672
CX_FN(cx_i32, cx_xz_lzma2_size, (const cx_u8* in, cx_usize n, cx_u64* info));
CX_FN(void, cx_xz_lzma2_start, (cx_u8* ctx, cx_u64 dict, cx_usize start));
CX_FN(cx_i32, cx_xz_lzma2, (cx_u8* ctx, const cx_u8* in, cx_usize n, cx_u8* out, cx_usize cap));
CX_FN(cx_i32, cx_xz_lzma1_start, (cx_u8* ctx, cx_u32 props, cx_u64 dict, cx_u64 size, cx_usize start));
CX_FN(cx_i32, cx_xz_lzma1, (cx_u8* ctx, const cx_u8* in, cx_usize n, cx_u8* out, cx_usize cap));
CX_FN(cx_usize, cx_xz_len, (const cx_u8* ctx));
CX_FN(cx_usize, cx_xz_used, (const cx_u8* ctx));
CX_FN(void, cx_xz_delta, (cx_u8* buf, cx_usize n, cx_u32 dist));
CX_FN(cx_i32, cx_xz_bcj, (cx_u32 id, cx_u8* buf, cx_usize n, cx_u32 start));
CX_FN(cx_u64, cx_xz_crc64, (cx_u64 crc, const cx_u8* p, cx_usize n));
/* Decodes blocks whose headers gave both sizes at once, on `parallel for`'s threads, each
 * CX_XZ_BLOCK numbers in `desc`, as calx_xz.c says, and sets ok[k] to whether block k decoded to
 * its size, with its padding and check right. */
#define CX_XZ_BLOCK 14
CX_FN(void, cx_xz_blocks, (const cx_u8* in, const cx_u64* desc, cx_usize n, cx_u8* out, cx_u8* ok));
/* For std.xz's Decompressor, which takes a file a piece at a time (CLX-179). `cx_xz_resume` counts
 * the input from 0 again and says whether more may come: then LZMA stops between symbols while a
 * symbol's most input is left, giving 2, and LZMA2 at a chunk that isn't all there, giving -3, so
 * each carries on when called again with more. `cx_xz_slide` moves what a decoder still needs to
 * the front of its output, matches' reach and all from `keep` on, and gives how far. A chain of
 * CX_XZ_CHAIN bytes undoes a block's filters before LZMA2 a piece at a time: `cx_xz_chain_start`
 * takes their IDs and arguments in the header's order, and `cx_xz_chain` takes what's come out of
 * LZMA2 and isn't through them all, from `at` into the block, and gives how much now is. */
CX_FN(void, cx_xz_resume, (cx_u8* ctx, cx_i32 partial));
CX_FN(cx_usize, cx_xz_slide, (cx_u8* ctx, cx_u8* buf, cx_usize keep));
#define CX_XZ_CHAIN 1024
CX_FN(void, cx_xz_chain_start, (cx_u8* ctx, const cx_u64* filters, cx_u32 count));
CX_FN(cx_usize, cx_xz_chain, (cx_u8* ctx, cx_u8* buf, cx_usize n, cx_u64 at, cx_i32 last));
/* LZMA2 and LZMA compression, in calx_xzenc.c, behind std.xz's `compress` (CLX-176).
 * `cx_xze_start` compresses `n` bytes in blocks, with the settings in `opt` that calx_xzenc.c
 * lists, on `parallel for`'s threads, and gives a handle: sizes[k] is how big block k's LZMA2 is,
 * with its end, and `cx_xze_take` copies it out. `cx_xze_end` frees it all. */
CX_FN(cx_u64, cx_xze_start, (const cx_u8* in, cx_u64 n, const cx_u64* opt, cx_u64* sizes));
CX_FN(cx_u64, cx_xze_blocks, (cx_u64 n, cx_u64 block));
CX_FN(void, cx_xze_take, (cx_u64 h, cx_u64 b, cx_u8* dst));
CX_FN(void, cx_xze_end, (cx_u64 h));
/* bzip2 decompression, in calx_bz2.c, behind std.bz2 (CLX-400). A context is `cx_bz2_ctx_size()`
 * bytes, aligned as cx_alloc aligns, set up by `cx_bz2_init` and given back by `cx_bz2_end`.
 * `cx_bz2_start` starts a stream at in[at], and `cx_bz2_run` decodes it from in[0..n) onto
 * out[*len..cap), moving *len on: 0 at the stream's end, after which `cx_bz2_used` is the byte
 * after it; 1 when out is full, to be called again with more room; or a negative error: -1 not
 * bzip2, -2 corrupt, -3 a CRC that doesn't match, -4 the input ends inside the stream. */
CX_FN(cx_usize, cx_bz2_ctx_size, (void));
CX_FN(void, cx_bz2_init, (cx_u8* ctx));
CX_FN(void, cx_bz2_end, (cx_u8* ctx));
CX_FN(void, cx_bz2_start, (cx_u8* ctx, cx_usize at));
CX_FN(cx_i32, cx_bz2_run, (cx_u8* ctx, const cx_u8* in, cx_usize n, cx_u8* out, cx_usize* len, cx_usize cap));
CX_FN(cx_usize, cx_bz2_used, (const cx_u8* ctx));
/* bzip2 compression, in calx_bz2enc.c, behind std.bz2's `compress` (CLX-400).
 * `cx_bz2e_compress` compresses in[0..n) at a level from 1 to 9 as Python's bz2.compress does and
 * gives a handle to the stream: `cx_bz2e_size` is its size, and `cx_bz2e_take` copies it out and
 * frees it. */
CX_FN(cx_u64, cx_bz2e_compress, (const cx_u8* in, cx_u64 n, cx_u32 level));
CX_FN(cx_u64, cx_bz2e_size, (cx_u64 h));
CX_FN(void, cx_bz2e_take, (cx_u64 h, cx_u8* dst));
/* Zstandard decompression, in calx_zstd.c, behind std.zstd (CLX-181). `cx_zstd_frame` starts the
 * frame at in[at..n) in a context of `cx_zstd_ctx_size()` bytes, and `cx_zstd_blocks` decodes its
 * blocks straight onto `out`; `cx_zstd_dict` reads a dictionary's tables into
 * `cx_zstd_ent_size()` bytes. They give calx_zstd.c's ZS_ codes, negative for errors. */
CX_FN(cx_usize, cx_zstd_ctx_size, (void));
CX_FN(cx_usize, cx_zstd_ent_size, (void));
CX_FN(void, cx_zstd_init, (cx_u8* ctx));
CX_FN(void, cx_zstd_end, (cx_u8* ctx));
CX_FN(cx_i32, cx_zstd_dict, (const cx_u8* d, cx_usize n, cx_u8* ent, cx_u64* info));
CX_FN(cx_i32, cx_zstd_frame, (cx_u8* ctx, const cx_u8* in, cx_usize n, cx_usize at, const cx_u8* ent, cx_u32 dict_id, cx_u64 window_max, cx_u64* info));
CX_FN(cx_i32, cx_zstd_blocks,
      (cx_u8* ctx, const cx_u8* in, cx_usize n, cx_u8* out, cx_usize start, cx_usize* len, cx_usize cap, cx_usize limit, const cx_u8* dict, cx_usize dict_n, cx_u64* info));
CX_FN(cx_u64, cx_zstd_xxh64, (const cx_u8* p, cx_usize n, cx_u64 seed));
/* A trained dictionary's tables as the compressor takes them, in `cx_zstd_dict_params_size()`
 * bytes (CLX-186). */
CX_FN(cx_usize, cx_zstd_dict_params_size, (void));
CX_FN(cx_i32, cx_zstd_dict_params, (const cx_u8* d, cx_usize n, cx_u8* out));
/* A frame a block at a time, for std.zstd's Decompressor (CLX-413): `cx_zstd_block` decodes the
 * block at in[at..n) onto out[*pos..), matching back through out[start..*pos), and
 * `cx_zstd_block_end` checks the frame's size and checksum after its last. XXH64 a piece at a time,
 * in a state of `cx_zstd_xxh_size()` bytes, for its Compressor's checksum. */
CX_FN(cx_i32, cx_zstd_block, (cx_u8* ctx, const cx_u8* in, cx_usize n, cx_usize at, cx_u8* out, cx_usize start, cx_usize* pos, cx_usize cap, cx_u64* info));
CX_FN(cx_i32, cx_zstd_block_end, (cx_u8* ctx, const cx_u8* in, cx_usize n, cx_usize at, cx_u64* info));
CX_FN(cx_usize, cx_zstd_xxh_size, (void));
CX_FN(void, cx_zstd_xxh_start, (cx_u8* state));
CX_FN(void, cx_zstd_xxh_add, (cx_u8* state, const cx_u8* p, cx_usize n));
CX_FN(cx_u64, cx_zstd_xxh_end, (const cx_u8* state));
/* Zstandard compression, in calx_zstdenc.c, behind std.zstd's `compress` (CLX-183).
 * `cx_zse_compress` writes the frame for in[0..n) at `level` into out, which has
 * `cx_zse_bound(n)` bytes, and gives its size; flags 1 asks for a checksum, which std.zstd
 * appends. `cx_zse_compress_dict` does it with a dictionary's content, its whole size, which
 * picks a small input's settings as libzstd does (CLX-189), its ID and, if has_params, tables
 * (CLX-186), and its key from `cx_zse_dict_key`, which the tables kept for its content are found
 * by, or 0 to find them by the content (CLX-190). */
CX_FN(cx_u64, cx_zse_bound, (cx_u64 n));
CX_FN(cx_u64, cx_zse_compress, (const cx_u8* in, cx_u64 n, cx_u8* out, cx_i32 level, cx_u32 flags));
CX_FN(cx_u64, cx_zse_compress_dict, (const cx_u8* in, cx_u64 n, cx_u8* out, cx_i32 level, cx_u32 flags, const cx_u8* content, cx_u64 content_n,
                                     cx_u64 dict_n, cx_u32 dict_id, const cx_u8* params, cx_u32 has_params, cx_u64 key));
CX_FN(cx_u64, cx_zse_dict_key, (void));
/* A frame of unknown size a job at a time, for std.zstd's Compressor (CLX-413):
 * `cx_zse_stream_params` gives a level's job size, reach and window log, and `cx_zse_stream_job`
 * compresses text[pre..pre + n) after text[0..pre) as the frame's next blocks into out, which has
 * `cx_zse_bound(n)` bytes, and gives their size. */
CX_FN(void, cx_zse_stream_params, (cx_i32 level, cx_u64* info));
CX_FN(cx_u64, cx_zse_stream_job, (cx_i32 level, const cx_u8* text, cx_u64 pre, cx_u64 n, cx_u32 first, cx_u32 last, cx_u8* out));
/* Trains a dictionary of at most cap bytes from count samples laid one after another, sizes[i]
 * bytes each, as libzstd's ZDICT_trainFromBuffer does (CLX-191): writes it into out and gives its
 * size, or 0 for too few samples or bytes, or a cap under 256. */
CX_FN(cx_u64, cx_zse_train, (const cx_u8* samples, const cx_u64* sizes, cx_u64 count, cx_u8* out, cx_u64 cap, cx_i32 level));
/* As libzstd's ZDICT_finalizeDictionary: content[0..cn) with tables for `level` from the samples,
 * at most cap bytes, into out: gives its size, or 0 for a cap under 256 or the content's size. */
CX_FN(cx_u64, cx_zse_finalize, (const cx_u8* content, cx_u64 cn, const cx_u8* samples, const cx_u64* sizes, cx_u64 count, cx_u8* out, cx_u64 cap, cx_i32 level));

/* SQLite, in calx_sqlite.c over runtime/sqlite/sqlite3.c, behind std.sqlite (CLX-108). A connection
 * and a statement are each a number, the pointer behind it. A call that fails leaves SQLite's
 * extended result code and a copy of its message in the connection, for `cx_sqlite_error_code`,
 * `cx_sqlite_error_len` and `cx_sqlite_error_copy`. Text and bytes come out as a length, then a
 * copy into room that long. */
CX_FN(cx_i64, cx_sqlite_open, (const cx_u8* path, cx_usize n, cx_bool read_only, cx_bool no_follow, cx_bool restricted));
CX_FN(cx_i32, cx_sqlite_close, (cx_i64 h));
CX_FN(cx_i32, cx_sqlite_limit, (cx_i64 h, cx_i32 category, cx_i32 value));
CX_FN(cx_i32, cx_sqlite_busy_timeout, (cx_i64 h, cx_i32 ms));
CX_FN(cx_bool, cx_sqlite_read_only, (cx_i64 s));
CX_FN(cx_i64, cx_sqlite_progress, (cx_i64 h, cx_u64 instructions, cx_u32 timeout_ms, cx_u32 cpu_ms));
CX_FN(void, cx_sqlite_clear_progress, (cx_i64 h));
CX_FN(void, cx_sqlite_cancel, (cx_i64 token));
CX_FN(void, cx_sqlite_token_drop, (cx_i64 token));
CX_FN(cx_i32, cx_sqlite_error_code, (cx_i64 h));
CX_FN(cx_usize, cx_sqlite_error_len, (cx_i64 h));
CX_FN(void, cx_sqlite_error_copy, (cx_i64 h, cx_u8* out));
CX_FN(cx_i64, cx_sqlite_prepare, (cx_i64 h, const cx_u8* sql, cx_usize n, cx_bool strict));
CX_FN(void, cx_sqlite_release, (cx_i64 h, cx_i64 s));
CX_FN(cx_i32, cx_sqlite_bind_null, (cx_i64 h, cx_i64 s, cx_i32 i));
CX_FN(cx_i32, cx_sqlite_bind_int, (cx_i64 h, cx_i64 s, cx_i32 i, cx_i64 v));
CX_FN(cx_i32, cx_sqlite_bind_real, (cx_i64 h, cx_i64 s, cx_i32 i, cx_f64 v));
CX_FN(cx_i32, cx_sqlite_bind_text, (cx_i64 h, cx_i64 s, cx_i32 i, const cx_u8* p, cx_usize n));
CX_FN(cx_i32, cx_sqlite_bind_blob, (cx_i64 h, cx_i64 s, cx_i32 i, const cx_u8* p, cx_usize n));
CX_FN(cx_i32, cx_sqlite_parameter_count, (cx_i64 s));
CX_FN(cx_i32, cx_sqlite_parameter_index, (cx_i64 s, const cx_u8* name, cx_usize n));
CX_FN(cx_i32, cx_sqlite_step, (cx_i64 h, cx_i64 s));
CX_FN(cx_i64, cx_sqlite_run, (cx_i64 h, cx_i64 s));
CX_FN(void, cx_sqlite_reset, (cx_i64 s));
CX_FN(void, cx_sqlite_clear, (cx_i64 s));
CX_FN(cx_i32, cx_sqlite_column_count, (cx_i64 s));
CX_FN(cx_i32, cx_sqlite_column_type, (cx_i64 s, cx_i32 col));
CX_FN(cx_i32, cx_sqlite_column_bytes, (cx_i64 h, cx_i64 s, cx_i32 col));
CX_FN(cx_i32, cx_sqlite_enable_memstatus, (void));
CX_FN(cx_i64, cx_sqlite_column_int, (cx_i64 s, cx_i32 col));
CX_FN(cx_f64, cx_sqlite_column_real, (cx_i64 s, cx_i32 col));
CX_FN(cx_usize, cx_sqlite_column_text_len, (cx_i64 s, cx_i32 col));
CX_FN(void, cx_sqlite_column_text_copy, (cx_i64 s, cx_i32 col, cx_u8* out));
CX_FN(cx_usize, cx_sqlite_column_blob_len, (cx_i64 s, cx_i32 col));
CX_FN(void, cx_sqlite_column_blob_copy, (cx_i64 s, cx_i32 col, cx_u8* out));
CX_FN(cx_usize, cx_sqlite_column_name_len, (cx_i64 s, cx_i32 col));
CX_FN(void, cx_sqlite_column_name_copy, (cx_i64 s, cx_i32 col, cx_u8* out));
CX_FN(cx_i32, cx_sqlite_exec, (cx_i64 h, const cx_u8* sql, cx_usize n));
CX_FN(cx_i64, cx_sqlite_last_insert_id, (cx_i64 h));
CX_FN(cx_i32, cx_sqlite_autocommit, (cx_i64 h));
CX_FN(cx_i64, cx_sqlite_backup_start, (cx_i64 h, cx_i64 target));
CX_FN(cx_i32, cx_sqlite_backup_step, (cx_i64 h, cx_i64 b, cx_i32 pages));
CX_FN(cx_i32, cx_sqlite_backup_pages, (cx_i64 b));
CX_FN(cx_i32, cx_sqlite_backup_remaining, (cx_i64 b));
CX_FN(void, cx_sqlite_backup_finish, (cx_i64 h, cx_i64 b));
CX_FN(cx_usize, cx_sqlite_version_len, (void));
CX_FN(void, cx_sqlite_version_copy, (cx_u8* out));

/* Opus, in calx_opus.c over runtime/opus's libopus, behind std.opus (CLX-575). A decoder's or
 * encoder's state is `cx_opus_dec_size` or `cx_opus_enc_size` bytes std.opus holds, set up in
 * place by `cx_opus_dec_init` and `cx_opus_enc_init`. Each gives libopus's codes: a count, or a
 * negative OPUS_ error. `_set` and `_get` are libopus's controls that take or give one int. */
CX_FN(cx_usize, cx_opus_dec_size, (cx_i32 channels));
CX_FN(cx_i32, cx_opus_dec_init, (cx_u8* st, cx_i32 rate, cx_i32 channels));
CX_FN(cx_i32, cx_opus_decode, (cx_u8* st, const cx_u8* data, cx_i32 n, cx_i16* out, cx_i32 frame_max, cx_i32 fec));
CX_FN(void, cx_opus_dec_reset, (cx_u8* st));
CX_FN(cx_u32, cx_opus_dec_range, (const cx_u8* st));
CX_FN(cx_i32, cx_opus_dec_set, (cx_u8* st, cx_i32 request, cx_i32 value));
CX_FN(cx_i32, cx_opus_dec_get, (const cx_u8* st, cx_i32 request, cx_i32* value));
CX_FN(cx_usize, cx_opus_enc_size, (cx_i32 channels));
CX_FN(cx_i32, cx_opus_enc_init, (cx_u8* st, cx_i32 rate, cx_i32 channels, cx_i32 application));
CX_FN(cx_i32, cx_opus_encode, (cx_u8* st, const cx_i16* pcm, cx_i32 frame, cx_u8* out, cx_i32 cap));
CX_FN(cx_i32, cx_opus_enc_set, (cx_u8* st, cx_i32 request, cx_i32 value));
CX_FN(cx_i32, cx_opus_enc_get, (const cx_u8* st, cx_i32 request, cx_i32* value));
CX_FN(cx_u32, cx_opus_enc_range, (const cx_u8* st));
CX_FN(void, cx_opus_enc_reset, (cx_u8* st));
CX_FN(cx_i32, cx_opus_packet_samples, (const cx_u8* data, cx_i32 n, cx_i32 rate));
CX_FN(cx_i32, cx_opus_packet_frames, (const cx_u8* data, cx_i32 n));
CX_FN(cx_i32, cx_opus_packet_bandwidth, (const cx_u8* data));
CX_FN(cx_usize, cx_opus_version_len, (void));
CX_FN(void, cx_opus_version_copy, (cx_u8* out));

/* Files and directories, in calx_fs.c, behind std.fs. A handle is an `cx_i64`, negative when
 * opening failed; a function that fails returns 0 or a negative number and leaves why for
 * `cx_fs_error_kind` and `cx_fs_error_code`, and one that makes text or a list leaves it for
 * `cx_fs_result_len` and `cx_fs_result_copy`, each per thread. They're declared here, as every
 * function std calls is, so a library reaches them through the program (D123, CLX-154). */
CX_FN(cx_i32, cx_fs_absolute, (const cx_u8* path, cx_usize len));
CX_FN(cx_i32, cx_fs_close, (cx_i64 h));
CX_FN(cx_i32, cx_fs_copy, (const cx_u8* from, cx_usize from_len, const cx_u8* to, cx_usize to_len));
CX_FN(cx_i32, cx_fs_current_dir, (void));
CX_FN(cx_i32, cx_fs_error_code, (void));
CX_FN(cx_u32, cx_fs_error_kind, (void));
CX_FN(cx_u32, cx_fs_kind, (const cx_u8* path, cx_usize len, cx_u32 follow));
CX_FN(cx_i32, cx_fs_list, (const cx_u8* path, cx_usize len));
CX_FN(cx_i32, cx_fs_list_typed, (const cx_u8* path, cx_usize len));
CX_FN(cx_i64, cx_fs_lock, (const cx_u8* path, cx_usize len, const cx_u8* bytes, cx_usize n));
CX_FN(cx_i32, cx_fs_make_dir, (const cx_u8* path, cx_usize len));
CX_FN(cx_i32, cx_fs_make_link, (const cx_u8* target, cx_usize target_len, const cx_u8* path, cx_usize len));
CX_FN(cx_i64, cx_fs_open, (const cx_u8* path, cx_usize len, cx_u32 write));
CX_FN(cx_i64, cx_fs_create_new, (const cx_u8* path, cx_usize len, cx_u32 mode));
CX_FN(cx_i64, cx_fs_read, (cx_i64 h, cx_u8* to, cx_usize n));
CX_FN(cx_i32, cx_fs_read_link, (const cx_u8* path, cx_usize len));
CX_FN(cx_i32, cx_fs_real_path, (const cx_u8* path, cx_usize len));
CX_FN(cx_i32, cx_fs_remove_dir, (const cx_u8* path, cx_usize len));
CX_FN(cx_i32, cx_fs_remove_file, (const cx_u8* path, cx_usize len));
CX_FN(cx_i32, cx_fs_rename, (const cx_u8* from, cx_usize from_len, const cx_u8* to, cx_usize to_len, cx_u32 how));
CX_FN(void, cx_fs_result_copy, (cx_u8* to));
CX_FN(cx_usize, cx_fs_result_len, (void));
CX_FN(cx_i32, cx_fs_seek, (cx_i64 h, cx_u64 at));
CX_FN(cx_u8, cx_fs_separator, (void));
CX_FN(cx_i32, cx_fs_set_current_dir, (const cx_u8* path, cx_usize len));
CX_FN(cx_i32, cx_fs_set_mode, (const cx_u8* path, cx_usize len, cx_u32 mode));
CX_FN(cx_i32, cx_fs_disk_usage, (const cx_u8* path, cx_usize len, cx_u64* out));
CX_FN(cx_i32, cx_fs_set_modified, (const cx_u8* path, cx_usize len, cx_i64 ms));
CX_FN(cx_i64, cx_fs_size, (cx_i64 h));
CX_FN(cx_i32, cx_fs_stat, (const cx_u8* path, cx_usize len));
CX_FN(cx_u32, cx_fs_stat_mode, (void));
CX_FN(cx_u32, cx_fs_stat_kind, (void));
CX_FN(cx_i32, cx_fs_handle_stat, (cx_i64 h));
CX_FN(cx_i64, cx_fs_stat_modified, (void));
CX_FN(cx_i64, cx_fs_stat_size, (void));
CX_FN(cx_i32, cx_fs_sync, (cx_i64 h));
CX_FN(cx_i32, cx_fs_temp_dir, (void));
CX_FN(cx_i32, cx_fs_unlock, (cx_i64 h));
CX_FN(cx_i32, cx_fs_write, (cx_i64 h, const cx_u8* from, cx_usize n));

/* Other programs, in calx_proc.c, behind std.process: started in a group that ends with the
 * program, talked to while they run, and waited for. Errors and results are left per thread, as
 * calx_fs.c leaves them. */
CX_FN(cx_usize, cx_proc_available, (cx_i64 h, cx_u32 i));
CX_FN(void, cx_proc_close_input, (cx_i64 h));
CX_FN(cx_i32, cx_proc_code, (cx_i64 h));
CX_FN(cx_bool, cx_proc_confine_ready, (void));
CX_FN(cx_bool, cx_proc_confine_remove, (const cx_u8* name, cx_usize n));
CX_FN(cx_bool, cx_proc_confine_setup, (cx_bool undo));
CX_FN(cx_bool, cx_proc_confine_supported, (void));
CX_FN(cx_i32, cx_proc_error_code, (void));
CX_FN(cx_u32, cx_proc_error_kind, (void));
CX_FN(cx_i32, cx_proc_exe, (void));
CX_FN(void, cx_proc_free, (cx_i64 h));
CX_FN(void, cx_proc_full_speed, (void));
CX_FN(cx_i64, cx_proc_group, (void));
CX_FN(void, cx_proc_group_free, (cx_i64 g));
CX_FN(cx_u32, cx_proc_id, (cx_i64 h));
CX_FN(void, cx_proc_kill, (cx_i64 h));
CX_FN(void, cx_proc_kill_tree, (cx_i64 h));
CX_FN(cx_i64, cx_proc_line, (cx_i64 h, cx_u64 until, cx_bool wake));
CX_FN(void, cx_proc_machine_cpu, (cx_u64* out));
/* The machine's RAM and what's available, its processors, and the time since it started and when
 * (CLX-378). */
CX_FN(void, cx_proc_machine_memory, (cx_u64* out));
CX_FN(cx_u32, cx_proc_machine_processors, (void));
CX_FN(void, cx_proc_machine_up, (cx_u64* out));
CX_FN(cx_i32, cx_proc_poll, (cx_i64 h));
CX_FN(void, cx_proc_result_copy, (cx_u8* to));
CX_FN(cx_usize, cx_proc_result_len, (void));
CX_FN(cx_i32, cx_proc_send_signal, (cx_i64 h, cx_i32 sig));
CX_FN(cx_i32, cx_proc_set_affinity, (const cx_u32* cpus, cx_usize n));
CX_FN(cx_i32, cx_proc_signal, (cx_i64 h));
CX_FN(void, cx_proc_usage, (cx_i64 h, cx_u64* out));
CX_FN(cx_i64, cx_proc_some, (cx_i64 h, cx_u64 until, cx_bool wake));
CX_FN(cx_i64, cx_proc_some_errors, (cx_i64 h, cx_u64 until, cx_bool wake));
CX_FN(cx_i64, cx_proc_spawn, (const cx_u8* spec_p, cx_usize spec_n, const cx_u8* input, cx_usize input_n, cx_i64 g));
CX_FN(cx_i32, cx_proc_exec, (const cx_u8* spec_p, cx_usize spec_n));
CX_FN(cx_u32, cx_proc_reap, (cx_i32* out));
/* With `cx_proc_error_kind` 10, which stream's file couldn't be opened, times 16, and why (CLX-340). */
CX_FN(cx_u32, cx_proc_error_file, (void));
/* A process found by its ID, and when it started, in ms since 1970, which a later call checks, so
 * another given the ID once it ends isn't taken for it (CLX-375). */
CX_FN(cx_bool, cx_proc_find, (cx_u32 pid, cx_i64* since));
CX_FN(void, cx_proc_pid_usage, (cx_u32 pid, cx_i64 since, cx_u64* out));
CX_FN(cx_i32, cx_proc_pid_signal, (cx_u32 pid, cx_i64 since, cx_i32 sig));
CX_FN(cx_u32, cx_proc_state, (cx_i64 h));
CX_FN(void, cx_proc_stop, (cx_i64 h));
CX_FN(void, cx_proc_take, (cx_i64 h, cx_u32 i, cx_u8* to, cx_usize n));
CX_FN(void, cx_proc_wait, (cx_i64 h));
/* A child's wake (CLX-437): `cx_proc_waker` gives its handle, 0 if the system can't make one, and
 * `cx_proc_wake`, from any thread, makes the read waiting with `wake`, or the next, give -3; a
 * handle whose child was freed is left alone. */
CX_FN(cx_u64, cx_proc_waker, (cx_i64 h));
CX_FN(void, cx_proc_wake, (cx_u64 wh));
/* Wakes the poller `net`, through the hooks `cx_net_hooks` gave, each time something comes from
 * the child, its output, its errors, an end or its exit, or room in its input for what's queued,
 * and at once if output came that wasn't read, its output has ended or it has exited (CLX-440). 0
 * if the system can't watch it. */
CX_FN(cx_bool, cx_proc_wake_on, (cx_i64 h, cx_usize hooks, cx_u64 net));
CX_FN(cx_usize, cx_proc_wait_any, (const cx_i64* hs, cx_usize n));
CX_FN(cx_i32, cx_proc_wait_exit, (cx_i64 h, cx_u64 until));
CX_FN(cx_i32, cx_proc_which, (const cx_u8* name, cx_usize n));
CX_FN(cx_i32, cx_proc_write, (cx_i64 h, const cx_u8* d, cx_usize n));

/* This process, the terminal and sleeping, in calx_rt.c: std.process's memory, CPU time,
 * processors and `exit`, std.term's raw mode and size, whether standard output is a terminal, and
 * `std.thread.sleep`. */
CX_FN(cx_u64, cx_process_cpu_ns, (void));
CX_FN(void, cx_process_exit, (cx_u8 code));
CX_FN(cx_u64, cx_process_memory, (void));
CX_FN(cx_u64, cx_process_memory_limit, (void));
CX_FN(cx_u32, cx_process_processors, (void));
CX_FN(cx_u32, cx_out_is_terminal, (void));
CX_FN(void, cx_term_at_exit, (const cx_u8* p, cx_usize n));
CX_FN(void, cx_term_cooked, (void));
CX_FN(cx_u32, cx_term_raw, (void));
CX_FN(cx_usize, cx_term_read, (cx_u8* p, cx_usize n));
CX_FN(cx_u64, cx_term_size, (void));

/* Signals the program handles, in calx_signal.c, behind std.signal (CLX-377). */
CX_FN(void, cx_signal_handle, (cx_u32 kinds));
CX_FN(cx_u32, cx_signal_take, (void));
CX_FN(cx_bool, cx_signal_pending, (void));
CX_FN(cx_u32, cx_signal_wait, (cx_i64 timeout_ms));
CX_FN(cx_bool, cx_signal_raise, (cx_u32 kind));
CX_FN(void, cx_signal_hold, (void));
CX_FN(cx_bool, cx_signal_service, (void));
CX_FN(void, cx_thread_sleep, (cx_u64 ns));
/* Whether the static library this thread works for has stopped since the thread started: by a
 * panic, or by its host's `calx_shutdown`. Always false in a program (CLX-407). */
CX_FN(cx_bool, cx_thread_stopping, (void));
/* The stacks of the program's threads, and an end to it that works when they're stuck, in
 * calx_stacks.c, behind std.stacks (CLX-850). */
CX_FN(void, cx_stacks_prepare, (void));
CX_FN(cx_u64, cx_stacks_id, (void));
CX_FN(cx_u8*, cx_stacks_look, (cx_u64 only, cx_u64 ns));
CX_FN(void, cx_stacks_free, (cx_u8* set));
CX_FN(cx_usize, cx_stacks_count, (const cx_u8* set));
CX_FN(cx_u64, cx_stacks_number, (const cx_u8* set, cx_usize i, cx_u32 which));
CX_FN(cx_u64, cx_stacks_call, (const cx_u8* set, cx_usize i, cx_usize k));
CX_FN(const cx_u8*, cx_stacks_text, (const cx_u8* set, cx_usize i, cx_u32 which));
CX_FN(cx_usize, cx_stacks_text_len, (const cx_u8* set, cx_usize i, cx_u32 which));
CX_FN(const cx_u8*, cx_stacks_context_text, (const cx_u8* set, cx_usize i, cx_usize k));
CX_FN(cx_usize, cx_stacks_context_len, (const cx_u8* set, cx_usize i, cx_usize k));
CX_FN(cx_u32, cx_stacks_context_values, (const cx_u8* set, cx_usize i, cx_usize k));
CX_FN(cx_i64, cx_stacks_context_value, (const cx_u8* set, cx_usize i, cx_usize k, cx_u32 j));
CX_FN(cx_usize, cx_stacks_settle, (cx_u64* calls, cx_usize n));
CX_FN(cx_u8*, cx_stacks_names, (const cx_u64* calls, const cx_u32* counts, cx_usize n));
CX_FN(const cx_u8*, cx_stacks_names_text, (const cx_u8* names, cx_usize i));
CX_FN(cx_usize, cx_stacks_names_len, (const cx_u8* names, cx_usize i));
CX_FN(void, cx_stacks_names_free, (cx_u8* names));
CX_FN(cx_usize, cx_stacks_place, (cx_u64 at, cx_u8* out, cx_usize cap));
CX_FN(void, cx_stacks_exit_in, (cx_u32 ms, cx_i32 status));
/* What threads sleep on and are woken by, and a debug build's check of the order locks are taken in,
 * in calx_sync.c, behind std.sync and the modules that use it. An event and a lock are given as
 * their addresses. A wait gives an event's index or 0, -1 once its time is up, and -2 once the
 * static library its thread works for has stopped. */
CX_FN(cx_i32, cx_sync_wait, (cx_u32* word, cx_u32 seen, cx_u64 ns));
CX_FN(void, cx_sync_wake_one, (cx_u32* word));
CX_FN(void, cx_sync_wake_all, (cx_u32* word));
CX_FN(cx_bool, cx_sync_in_loop, (void));
CX_FN(cx_usize, cx_sync_here, (void));
/* A number no other call in this process gave, from 1. */
CX_FN(cx_u64, cx_sync_serial, (void));
CX_FN(cx_usize, cx_sync_event_new, (cx_bool manual));
CX_FN(cx_usize, cx_sync_event_given, (cx_u64 object));
CX_FN(cx_u64, cx_sync_event_object, (cx_usize at));
CX_FN(void, cx_sync_event_share, (cx_usize at));
CX_FN(void, cx_sync_event_drop, (cx_usize at));
CX_FN(void, cx_sync_event_set, (cx_usize at));
CX_FN(cx_bool, cx_sync_event_reset, (cx_usize at));
CX_FN(cx_usize, cx_sync_events_most, (void));
CX_FN(cx_i32, cx_sync_wait_any, (const cx_usize* events, cx_usize n, cx_u64 ns));
CX_FN(cx_usize, cx_sync_lock_new, (const cx_u8* name, cx_usize len));
CX_FN(void, cx_sync_lock_share, (cx_usize at));
CX_FN(void, cx_sync_lock_drop, (cx_usize at));
CX_FN(cx_u64, cx_sync_lock_node, (cx_usize at));
CX_FN(cx_u32, cx_sync_lock_take, (cx_usize at, cx_u32 wait));
CX_FN(void, cx_sync_lock_give, (cx_usize at));
CX_FN(cx_bool, cx_sync_order_checked, (void));
CX_FN(cx_u64, cx_sync_order_node, (const cx_u8* name, cx_usize len, cx_bool task));
CX_FN(void, cx_sync_order_forget, (cx_u64 node));
CX_FN(cx_usize, cx_sync_order_before, (cx_u64 node, const cx_u8* at, cx_usize len));
CX_FN(const cx_u8*, cx_sync_order_why, (void));
CX_FN(void, cx_sync_order_held, (cx_u64 node, const cx_u8* at, cx_usize len));
CX_FN(void, cx_sync_order_given, (cx_u64 node));
CX_FN(void, cx_sync_order_globals, (void));
/* A thread's name, which a panic's hook is told, behind std.thread's `set_name` and `name`. */
CX_FN(void, cx_thread_set_name, (const cx_u8* name, cx_usize len));
CX_FN(const cx_u8*, cx_thread_name, (void));
CX_FN(cx_usize, cx_thread_name_len, (void));

/* std.panic (CLX-533, CLX-534): a thread's context, which a panic prints and its hook is given,
 * and a program's hook, on a thread of its own. A context's `src` is 0 for this thread's now, and
 * 1 for the panic the hook is given; a panic's `part` 0 for its message, 1 where it was, 2 its
 * trace and 3 its thread's name. */
CX_FN(void, cx_panic_push, (const cx_u8* text, cx_usize len, cx_u32 values, cx_i64 a, cx_i64 b, cx_i64 c, cx_i64 d));
CX_FN(cx_bool, cx_panic_pop, (void));
CX_FN(cx_usize, cx_panic_context_count, (cx_u32 src));
CX_FN(cx_usize, cx_panic_context_more, (cx_u32 src));
CX_FN(const cx_u8*, cx_panic_context_text, (cx_u32 src, cx_usize i));
CX_FN(cx_usize, cx_panic_context_text_len, (cx_u32 src, cx_usize i));
CX_FN(cx_u32, cx_panic_context_values, (cx_u32 src, cx_usize i));
CX_FN(cx_i64, cx_panic_context_value, (cx_u32 src, cx_usize i, cx_u32 k));
CX_FN(void, cx_panic_hook_arm, (cx_u32 deadline_ms));
CX_FN(cx_bool, cx_panic_hook_wait, (void));
CX_FN(void, cx_panic_hook_done, (void));
CX_FN(const cx_u8*, cx_panic_got, (cx_u32 part));
CX_FN(cx_usize, cx_panic_got_len, (cx_u32 part));

/* Hashing, for `Map` and `Set` (D94). The same value hashes the same on every platform and in
 * every run, so a table's layout, and the order a loop goes over it, depend only on what was
 * done to it. A word is mixed in with a folded multiply: the 128-bit product's halves, xored. */
#define CX_HASH_SEED 0x243F6A8885A308D3ull
#define CX_HASH_MUL 0x9E3779B97F4A7C15ull
CX_INLINE cx_u64 cx_hash_mix(cx_u64 a, cx_u64 b) {
    __uint128_t r = (__uint128_t)a * b;
    return (cx_u64)r ^ (cx_u64)(r >> 64);
}
CX_INLINE cx_u64 cx_hash_word(cx_u64 h, cx_u64 w) { return cx_hash_mix(h ^ w, CX_HASH_MUL); }
__attribute__((pure)) CX_FN(cx_u64, cx_hash_bytes, (const cx_u8* p, cx_usize n));
CX_INLINE cx_u64 cx_hash_str(cx_str s) {
    cx_usize n = s.len;
    const cx_u8* p = s.ptr;
    if (__builtin_expect(n <= 16, 1)) {
        cx_u64 h = CX_HASH_SEED ^ ((cx_u64)n * CX_HASH_MUL);
        cx_u64 a, b;
        if (n >= 8) {
            __builtin_memcpy(&a, p, 8);
            __builtin_memcpy(&b, p + n - 8, 8);
        } else if (n >= 4) {
            cx_u32 a32, b32;
            __builtin_memcpy(&a32, p, 4);
            __builtin_memcpy(&b32, p + n - 4, 4);
            a = a32;
            b = b32;
        } else if (n > 0) {
            a = ((cx_u64)p[0] << 16) | ((cx_u64)p[n >> 1] << 8) | p[n - 1];
            b = 0;
        } else {
            a = b = 0;
        }
        return cx_hash_mix(a ^ 0xE7037ED1A0B428DBull, b ^ h);
    }
    if (__builtin_expect(n <= 32, 1)) {
        cx_u64 h = CX_HASH_SEED ^ ((cx_u64)n * CX_HASH_MUL);
        cx_u64 w0, w1, a, b;
        __builtin_memcpy(&w0, p, 8);
        __builtin_memcpy(&w1, p + 8, 8);
        h = cx_hash_mix(w0 ^ 0xA0761D6478BD642Full, w1 ^ h);
        __builtin_memcpy(&a, p + n - 16, 8);
        __builtin_memcpy(&b, p + n - 8, 8);
        return cx_hash_mix(a ^ 0xE7037ED1A0B428DBull, b ^ h);
    }
    return cx_hash_bytes(p, n);
}

/* The tables behind `Map` and `Set`: open addressing, with a control byte per slot that's EMPTY,
 * DELETED, or the top 7 bits of the hash of what's there. Lookups compare 16 control bytes at
 * once, and the 16 after the last slot repeat the first 16, so a group never wraps. A table has
 * a power of two slots, at least 4, filled to at most 7/8. An empty table has no slots and a mask
 * of 0, and its control bytes are `cx_table_empty`'s, which every lookup stops at.
 *
 * One allocation holds the slots, then the control bytes: the slots end where the control bytes
 * start, so a table needs no pointer to its slots. They're in order, so slot `i` is at the slots'
 * start plus `i`, which a loop over lookups works out once; hashbrown's slots, which go back from
 * the control bytes, took a subtraction at every key, and lookups 10% longer (CLX-234). A linked
 * table's list comes after the control bytes (D109). */
#define CX_SLOT(S, ctrl, mask, i) (((S*)(ctrl) - ((mask) + 1))[i])
#define CX_CTRL_EMPTY ((cx_u8)0x80)
#define CX_CTRL_DELETED ((cx_u8)0xFE)
#define CX_GROUP 16
#define CX_NOT_FOUND ((cx_usize)-1)

/* Where the first byte that's `a` or `b` is in `p` up to `end`, or `end`: sixteen bytes at a time
 * with SSE2, which every x86-64 has, or NEON, which every Arm64 has, so a short part costs no call,
 * as memchr's would. NEON has no pmovmskb: the 16 compares, as eight 16-bit lanes shifted down 4
 * and cut to their low bytes, which is shrn, give 4 bits a byte (CLX-281). */
CX_INLINE const cx_u8* cx_find2(const cx_u8* p, const cx_u8* end, cx_u8 a, cx_u8 b) {
#if defined(__x86_64__)
    cx_v16 va = (cx_v16){0} + (char)a, vb = (cx_v16){0} + (char)b;
    while (end - p >= 16) {
        cx_v16 v;
        __builtin_memcpy(&v, p, 16);
        int m = __builtin_ia32_pmovmskb128((cx_v16)((v == va) | (v == vb)));
        if (m) return p + __builtin_ctz((unsigned)m);
        p += 16;
    }
#elif defined(__aarch64__)
    cx_v16 va = (cx_v16){0} + a, vb = (cx_v16){0} + b;
    while (end - p >= 16) {
        cx_v16 v;
        __builtin_memcpy(&v, p, 16);
        cx_v8 nibbles = __builtin_convertvector((cx_v16h)((v == va) | (v == vb)) >> 4, cx_v8);
        cx_u64 m;
        __builtin_memcpy(&m, &nibbles, 8);
        if (m) return p + (__builtin_ctzll(m) >> 2);
        p += 16;
    }
#endif
    while (p < end && *p != a && *p != b) p++;
    return p;
}
/* `find` and `split_once`: where `needle` first is in `hay`. A one-byte needle, as most are, a
 * space, a quote or a colon, is looked for here over the first 64 bytes, where the end of a field
 * mostly is, and past them by `cx_str_find`, whose memchr is quicker over long runs. Four calls
 * deep to memchr for a field of a few bytes cost a line of an access log more than its search
 * did (CLX-309). */
CX_INLINE cx_usize cx_text_find(cx_str hay, cx_str needle) {
    if (needle.len == 1) {
        cx_usize n = hay.len < 64 ? hay.len : 64;
        const cx_u8* e = cx_find2(hay.ptr, hay.ptr + n, needle.ptr[0], needle.ptr[0]);
        if (e < hay.ptr + n) return (cx_usize)(e - hay.ptr);
        if (n == hay.len) return CX_NOT_FOUND;
        cx_usize k = cx_str_find((cx_str){hay.ptr + n, hay.len - n}, needle);
        return k == CX_NOT_FOUND ? k : k + n;
    }
    return cx_str_find(hay, needle);
}
/* `reverse` on a list or an array whose elements are 1, 2, 4 or 8 bytes: 16 bytes from each end
 * at a time, each block's elements put in the other order and the two blocks swapped, then an
 * element at a time in the middle. Moving elements whole, it suits any type of those sizes. A
 * loop of swaps from both ends wasn't vectorized, as clang can't tell the ends never meet, and
 * took more of reverse-complement's time than pairing the bases did (CLX-308). */
typedef cx_u8 cx_bytes16 __attribute__((vector_size(16)));
CX_INLINE cx_bytes16 cx_reverse16(cx_bytes16 x, cx_usize size) {
    switch (size) {
        case 1: return __builtin_shufflevector(x, x, 15, 14, 13, 12, 11, 10, 9, 8, 7, 6, 5, 4, 3, 2, 1, 0);
        case 2: return __builtin_shufflevector(x, x, 14, 15, 12, 13, 10, 11, 8, 9, 6, 7, 4, 5, 2, 3, 0, 1);
        case 4: return __builtin_shufflevector(x, x, 12, 13, 14, 15, 8, 9, 10, 11, 4, 5, 6, 7, 0, 1, 2, 3);
        default: return __builtin_shufflevector(x, x, 8, 9, 10, 11, 12, 13, 14, 15, 0, 1, 2, 3, 4, 5, 6, 7);
    }
}
CX_INLINE void cx_reverse_elems(void* ptr, cx_usize n, cx_usize size) {
    cx_u8* a = (cx_u8*)ptr;
    cx_u8* z = a + n * size;
    while (z - a >= 32) {
        cx_bytes16 x, y;
        __builtin_memcpy(&x, a, 16);
        __builtin_memcpy(&y, z - 16, 16);
        x = cx_reverse16(x, size);
        y = cx_reverse16(y, size);
        __builtin_memcpy(a, &y, 16);
        __builtin_memcpy(z - 16, &x, 16);
        a += 16;
        z -= 16;
    }
    while ((cx_usize)(z - a) >= 2 * size) {
        z -= size;
        cx_u8 t[8];
        __builtin_memcpy(t, a, size);
        __builtin_memcpy(a, z, size);
        __builtin_memcpy(z, t, size);
        a += size;
    }
}
/* A loop over `s.split(sep)`: the next part from `*at`, and where the one after starts, or
 * CX_NOT_FOUND after the last. 0 when there are no more. */
CX_INLINE cx_bool cx_text_split_next(cx_str s, cx_str sep, cx_usize* at, cx_str* part) {
    cx_usize i = *at;
    if (i == CX_NOT_FOUND) return 0;
    if (sep.len == 1) {
        const cx_u8* e = cx_find2(s.ptr + i, s.ptr + s.len, sep.ptr[0], sep.ptr[0]);
        cx_usize k = (cx_usize)(e - s.ptr);
        *part = (cx_str){s.ptr + i, k - i};
        *at = k == s.len ? CX_NOT_FOUND : k + 1;
        return 1;
    }
    if (sep.len == 0) {
        if (i >= s.len) return 0;
        cx_usize j = i;
        cx_utf8_next(s.ptr, &j);
        *part = (cx_str){s.ptr + i, j - i};
        *at = j;
        return 1;
    }
    cx_usize k = cx_str_find((cx_str){s.ptr + i, s.len - i}, sep);
    if (k == CX_NOT_FOUND) {
        *part = (cx_str){s.ptr + i, s.len - i};
        *at = CX_NOT_FOUND;
        return 1;
    }
    *part = (cx_str){s.ptr + i, k};
    *at = i + k + sep.len;
    return 1;
}
/* A loop over `s.lines()`: the next line from `*at`, without the `\n`, `\r\n` or `\r` that ends
 * it, as Java's `readLine` and `std.io.Lines` end lines. */
CX_INLINE cx_bool cx_text_lines_next(cx_str s, cx_usize* at, cx_str* part) {
    cx_usize i = *at;
    if (i >= s.len) return 0;
    cx_usize j = (cx_usize)(cx_find2(s.ptr + i, s.ptr + s.len, '\n', '\r') - s.ptr);
    *part = (cx_str){s.ptr + i, j - i};
    *at = j + 1 + (j + 1 < s.len && s.ptr[j] == '\r' && s.ptr[j + 1] == '\n');
    return 1;
}
#ifdef CX_LIBRARY
/* A library's tables start at the program's, so either can free the other's (D123). */
extern const cx_u8* cx_table_empty_at;
#define cx_table_empty cx_table_empty_at
#else
extern const cx_u8 cx_table_empty[CX_GROUP];
#endif

#if defined(__SSE2__)
typedef char cx_group_v __attribute__((vector_size(16), aligned(1)));
CX_INLINE cx_u32 cx_group_match(const cx_u8* g, cx_u8 b) {
    cx_group_v v = *(const cx_group_v*)g;
    return (cx_u32)__builtin_ia32_pmovmskb128(v == (char)b);
}
/* EMPTY or DELETED: the control bytes with the top bit set. */
CX_INLINE cx_u32 cx_group_free(const cx_u8* g) {
    return (cx_u32)__builtin_ia32_pmovmskb128(*(const cx_group_v*)g);
}
#elif defined(__aarch64__)
/* NEON has no pmovmskb, but 16 bools, a bit each, cast to 16 bits compile to its compare, a mask
 * of each byte's bit and three pairwise adds, which is what they'd be by hand. The plain loops
 * below get that for a match, but the top bit's took 45 instructions (CLX-281). */
typedef cx_u8 cx_group_v __attribute__((vector_size(16), aligned(1)));
typedef signed char cx_group_s __attribute__((vector_size(16), aligned(1)));
typedef _Bool cx_group_b __attribute__((ext_vector_type(16)));
CX_INLINE cx_u32 cx_group_match(const cx_u8* g, cx_u8 b) {
    return (cx_u32)__builtin_bit_cast(cx_u16, __builtin_convertvector(*(const cx_group_v*)g == b, cx_group_b));
}
/* EMPTY or DELETED: the control bytes with the top bit set. */
CX_INLINE cx_u32 cx_group_free(const cx_u8* g) {
    return (cx_u32)__builtin_bit_cast(cx_u16, __builtin_convertvector(*(const cx_group_s*)g < 0, cx_group_b));
}
#else
CX_INLINE cx_u32 cx_group_match(const cx_u8* g, cx_u8 b) {
    cx_u32 m = 0;
    for (int i = 0; i < CX_GROUP; i++) m |= (cx_u32)(g[i] == b) << i;
    return m;
}
CX_INLINE cx_u32 cx_group_free(const cx_u8* g) {
    cx_u32 m = 0;
    for (int i = 0; i < CX_GROUP; i++) m |= (cx_u32)(g[i] >> 7) << i;
    return m;
}
#endif
CX_INLINE cx_u32 cx_group_empty(const cx_u8* g) { return cx_group_match(g, CX_CTRL_EMPTY); }
/* The slots that hold a value. A loop over a table goes a group at a time: from 0 in steps of
 * 16 while the step is at most the mask, then over these bits. A table smaller than a group has
 * EMPTY bytes after its slots, so only its own show. */
CX_INLINE cx_u32 cx_group_full(const cx_u8* g) { return ~cx_group_free(g) & 0xFFFFu; }
CX_INLINE cx_u8 cx_table_tag(cx_u64 h) { return (cx_u8)(h >> 57); }
/* How many values fit in a table of `buckets` slots. */
CX_INLINE cx_usize cx_table_capacity(cx_usize buckets) { return buckets < 8 ? buckets - 1 : buckets / 8 * 7; }
/* Sets slot `i`'s control byte, and its copy past the end if it has one. */
CX_INLINE void cx_table_set(cx_u8* ctrl, cx_usize mask, cx_usize i, cx_u8 c) {
    ctrl[i] = c;
    ctrl[((i - CX_GROUP) & mask) + CX_GROUP] = c;
}
/* The first EMPTY or DELETED slot where the hash `h` would go. A group can show a slot past the
 * end of a table smaller than a group, which wraps to a full one; then the first group has one. */
CX_INLINE cx_usize cx_table_free_slot(const cx_u8* ctrl, cx_usize mask, cx_u64 h) {
    cx_usize pos = (cx_usize)h & mask, stride = 0;
    for (;;) {
        cx_u32 bits = cx_group_free(ctrl + pos);
        if (bits) {
            cx_usize i = (pos + (cx_usize)__builtin_ctz(bits)) & mask;
            if (__builtin_expect(ctrl[i] < 0x80, 0)) i = (cx_usize)__builtin_ctz(cx_group_free(ctrl));
            return i;
        }
        stride += CX_GROUP;
        pos = (pos + stride) & mask;
    }
}
/* Marks slot `i` free after its value is taken out. It can become EMPTY, which ends lookups, only
 * if no lookup could have passed it: if a group around it already has an EMPTY. */
CX_INLINE cx_bool cx_table_erase(cx_u8* ctrl, cx_usize mask, cx_usize i) {
    cx_u32 before = cx_group_empty(ctrl + ((i - CX_GROUP) & mask));
    cx_u32 after = cx_group_empty(ctrl + i);
    /* The EMPTY bytes just before slot `i` and from it, counted without a branch: 16 when the
     * group has none. clang 19 counts a 16-bit value directly; before it, an extra bit stops the
     * count at 16. */
#if __has_builtin(__builtin_clzg)
    int lead = __builtin_clzg((cx_u16)before, 16);
    int trail = __builtin_ctzg((cx_u16)after, 16);
#else
    int lead = __builtin_clz((before << 16) | 0x8000u);
    int trail = __builtin_ctz(after | 0x10000u);
#endif
    cx_bool empty = lead + trail < CX_GROUP;
    cx_table_set(ctrl, mask, i, empty ? CX_CTRL_EMPTY : CX_CTRL_DELETED);
    return empty;
}
/* The slot count to grow to when a value needs room: double, or the same count again if half
 * the room went to DELETED slots, which rebuilding frees. */
CX_INLINE cx_usize cx_table_grown(cx_usize buckets, cx_usize len) {
    if (buckets == 0) return 4;
    return len + 1 <= cx_table_capacity(buckets) / 2 ? buckets : buckets * 2;
}
/* The slot count with room for `n` values. */
CX_FN(cx_usize, cx_table_buckets_for, (cx_usize n));
/* A table of `buckets` slots of `size` bytes, all EMPTY, with `extra` bytes after its control
 * bytes: gives the control bytes, with the slots before them. */
CX_FN(cx_u8*, cx_table_alloc, (cx_usize buckets, cx_usize size, cx_usize extra));
/* Frees what cx_table_alloc gave. */
CX_FN(void, cx_table_free, (cx_u8* ctrl, cx_usize buckets, cx_usize size, cx_usize extra));

/* A `LinkedMap` or a `LinkedSet` is a table as above with a list through its full slots, in the
 * order their keys went in (D109). The list is two `cx_u32`s a slot after the control bytes, so
 * both are in the same cache line: `link[2 * at]` is the one before and `link[2 * at + 1]` the one
 * after, where `at` is the slot plus 1. `at` 0 is the list's own head, whose links are its last
 * and first slots, so a list that's empty is two zeros, and taking a slot out or putting one in
 * takes no branch. Only full slots' links are ever read. */
CX_INLINE cx_usize cx_lk_bytes(cx_usize buckets) { return (buckets + 1) * 2 * sizeof(cx_u32); }
CX_INLINE cx_u32* cx_lk_links(cx_u8* ctrl, cx_usize mask) { return (cx_u32*)(ctrl + mask + 1 + CX_GROUP); }
/* The first slot plus 1 (`end` 1) or the last (`end` 0), or 0 when the table is empty. */
CX_INLINE cx_u32 cx_lk_end(cx_u8* ctrl, cx_usize mask, int end) { return mask ? cx_lk_links(ctrl, mask)[end] : 0; }
CX_INLINE void cx_lk_unlink(cx_u32* link, cx_usize i) {
    cx_u32 prev = link[2 * i + 2], next = link[2 * i + 3];
    link[2 * prev + 1] = next;
    link[2 * next] = prev;
}
CX_INLINE void cx_lk_push_back(cx_u32* link, cx_usize i) {
    cx_u32 at = (cx_u32)i + 1, last = link[0];
    link[2 * at] = last;
    link[2 * at + 1] = 0;
    link[2 * last + 1] = at;
    link[0] = at;
}
CX_INLINE void cx_lk_push_front(cx_u32* link, cx_usize i) {
    cx_u32 at = (cx_u32)i + 1, first = link[1];
    link[2 * at] = 0;
    link[2 * at + 1] = first;
    link[2 * first] = at;
    link[1] = at;
}
/* Moves slot `i`, which is in the list, to its front or its back. */
CX_INLINE void cx_lk_move(cx_u32* link, cx_usize i, cx_bool front) {
    if (link[front] == (cx_u32)i + 1) return;
    cx_lk_unlink(link, i);
    if (front) cx_lk_push_front(link, i);
    else cx_lk_push_back(link, i);
}
CX_COLD CX_FN(void, cx_panic_key, (const char* at));
/* A `Handle<T>`: the index of a slot in a `SlotMap<T>` and the generation it had when its value
 * went in (CLX-69). The same struct for every `T`. */
typedef struct {
    cx_u32 index;
    cx_u32 gen;
} cx_handle;
/* The handle as one number, which compares and hashes as the two do: the index, then the
 * generation. */
CX_INLINE cx_u64 cx_handle_key(cx_handle h) { return (cx_u64)h.index << 32 | h.gen; }
/* Prints `Handle(3, 1)`. */
CX_FN(void, cx_print_handle, (cx_handle h));
/* `m[h]` with a handle whose value was removed. */
CX_COLD CX_FN(void, cx_panic_handle, (cx_handle h, const char* at));
/* `m.range(a..b)` on a `SortedMap` or a `SortedSet`, with `b` before `a` (D112). */
CX_COLD CX_FN(void, cx_panic_range, (const char* at));
/* A panic that says `message`, as `(a..b).step_by(0)` does (CLX-101). */
CX_COLD CX_FN(void, cx_panic_text, (const char* at, const char* message));

/* `u64.div_wide(hi, lo, d)`: the 128-bit number `hi:lo` divided by `d`, which the caller has
 * checked is more than `hi`, so the quotient fits (CLX-102). x86-64 divides 128 bits by 64 in one
 * instruction, which clang's 128-bit `/` doesn't use, since it can't know the quotient fits.
 * Elsewhere it's Knuth's algorithm D for two digits of 32 bits by one of 64, as Hacker's Delight's
 * divlu does it: two of the processor's 64-bit divides, where a 128-bit `/` calls compiler-rt's
 * general __udivti3, slower, and which Visual Studio's C runtime doesn't have (CLX-276). */
CX_INLINE cx_u64 cx_div_wide_u64(cx_u64 hi, cx_u64 lo, cx_u64 d, cx_u64* rem) {
#if defined(__x86_64__)
    cx_u64 q, r;
    __asm__("divq %4" : "=a"(q), "=d"(r) : "a"(lo), "d"(hi), "rm"(d));
    *rem = r;
    return q;
#else
    const cx_u64 b = (cx_u64)1 << 32;
    /* Normalized, so the divisor's top bit is set and each estimate is at most 2 too big. */
    unsigned s = (unsigned)__builtin_clzll(d);
    d <<= s;
    cx_u64 un32 = s ? hi << s | lo >> (64 - s) : hi;
    cx_u64 un10 = lo << s;
    cx_u64 vn1 = d >> 32, vn0 = d & 0xFFFFFFFFu;
    cx_u64 un1 = un10 >> 32, un0 = un10 & 0xFFFFFFFFu;
    cx_u64 q1 = un32 / vn1, rhat = un32 - q1 * vn1;
    while (q1 >= b || q1 * vn0 > (rhat << 32 | un1)) {
        q1--;
        rhat += vn1;
        if (rhat >= b) break;
    }
    cx_u64 un21 = (un32 << 32 | un1) - q1 * d;
    cx_u64 q0 = un21 / vn1;
    rhat = un21 - q0 * vn1;
    while (q0 >= b || q0 * vn0 > (rhat << 32 | un0)) {
        q0--;
        rhat += vn1;
        if (rhat >= b) break;
    }
    *rem = ((un21 << 32 | un0) - q0 * d) >> s;
    return q1 << 32 | q0;
#endif
}
/* `q.remove_marked(marks)` on a `PriorityQueue`, without one mark for each element (D113). */
CX_COLD CX_FN(void, cx_panic_marks, (cx_usize marks, cx_usize length, const char* at));
/* `m.remove_marked(marks)` on an `OpenHashMap` or an `OpenHashSet`, without one mark for each key
 * (D173). */
CX_COLD CX_FN(void, cx_panic_key_marks, (cx_usize marks, cx_usize keys, const char* at));
/* An `OpenHashMap`'s or an `OpenHashSet`'s load factor isn't between 0 and 1, or it's asked for
 * more keys than fastutil's tables hold. */
CX_COLD CX_FN(void, cx_panic_load_factor, (const char* at));
CX_COLD CX_FN(void, cx_panic_table_size, (const char* at));

/* The tables behind `JavaHashMap` and `JavaHashSet`, in calx_jtable.c (D105): Java's HashMap,
 * which iterates in Java's order. `heads` is a power of two bins, each 0 when empty, the first
 * node plus one for a list, and minus that for a red-black tree. The nodes are in one array, each
 * starting with its key's spread hash and the next node in its bin, or -1; the compiler's node
 * type follows them with the key, or the key and value. A node that's removed waits in `spare`
 * for the next key. Tree bins keep their links in `tree`, beside the nodes, made with the first.
 * A table that keeps its order, `keep_order`, has `order`: its count of nodes, its room, then the
 * nodes in the order their keys went in, which a loop goes in instead. */
typedef struct {
    cx_i32 prev, parent, left, right;
    cx_bool red;
} cx_jtnode;
typedef struct {
    cx_i32* heads;    /* `cap` bins, or null before the first key */
    void* nodes;      /* room for `room` nodes, `used` of them handed out */
    cx_jtnode* tree;  /* the tree links, for `room` nodes, or null */
    cx_i32* order;    /* the count, the room and the nodes in the order they went in, or null */
    cx_u32 len;       /* the keys */
    cx_u32 cap;       /* the bins */
    cx_u32 thr;       /* Java's threshold: the table doubles when `len` passes it. Before the first
                       * table, the bins Java's `new HashMap<>(n)` asked for, or 0 for 16 */
    cx_u32 used;
    cx_u32 room;
    cx_u32 spare;     /* a removed node plus one, or 0; its `next` is the one removed before it */
} cx_jtable;
/* Whether node `a`'s key orders before (-1), with (0) or after (1) node `b`'s, for tree bins. */
typedef int (*cx_jt_order)(const void* nodes, cx_i32 a, cx_i32 b);
#define CX_JT_HASH(nodes, size, i) (((cx_i32*)((char*)(nodes) + (cx_usize)(i) * (size)))[0])
#define CX_JT_NEXT(nodes, size, i) (((cx_i32*)((char*)(nodes) + (cx_usize)(i) * (size)))[1])
/* Java spreads a key's `hashCode` so its top bits pick bins in small tables too. */
CX_INLINE cx_i32 cx_jt_spread(cx_i32 h) { return h ^ (cx_i32)((cx_u32)h >> 16); }
/* The first node of a bin, or -1. */
CX_INLINE cx_i32 cx_jt_first(cx_i32 head) { return (head < 0 ? -head : head) - 1; }
CX_INLINE cx_i32 cx_java_long_hash(cx_u64 v) { return (cx_i32)(v ^ (v >> 32)); }
/* `Float.hashCode` and `Double.hashCode`: the bits, with every NaN as Java's one NaN. */
CX_INLINE cx_i32 cx_java_float_hash(cx_f32 f) {
    cx_u32 b = 0x7FC00000u;
    if (f == f) __builtin_memcpy(&b, &f, 4);
    return (cx_i32)b;
}
CX_INLINE cx_i32 cx_java_double_hash(cx_f64 d) {
    cx_u64 b = 0x7FF8000000000000ull;
    if (d == d) __builtin_memcpy(&b, &d, 8);
    return (cx_i32)(b ^ (b >> 32));
}
/* The bins Java's `new HashMap<>(n)` starts with: the power of two at least `n`. */
CX_FN(cx_u32, cx_jt_size_for, (cx_usize n));
/* A node for a new key, with its hash and `next` still to set. The nodes can move. */
CX_FN(cx_i32, cx_jt_new_node, (cx_jtable* m, cx_usize size));
CX_INLINE cx_i32 cx_jt_alloc_node(cx_jtable* m, cx_usize size) {
    if (__builtin_expect(!m->spare && m->used < m->room, 1)) return (cx_i32)m->used++;
    return cx_jt_new_node(m, size);
}
CX_INLINE void cx_jt_release(cx_jtable* m, cx_usize size, cx_i32 i) {
    CX_JT_NEXT(m->nodes, size, i) = (cx_i32)m->spare - 1;
    m->spare = (cx_u32)i + 1;
}
/* Java's resize: the first table, or twice the bins, each bin split in order. */
CX_FN(void, cx_jt_resize, (cx_jtable* m, cx_usize size, cx_jt_order order));
/* A list bin that a key made too long: a tree, or a table twice the size if it's small. */
CX_FN(void, cx_jt_treeify_bin, (cx_jtable* m, cx_usize size, cx_jt_order order, cx_i32 h));
/* Adds the node `x`, with its hash and key set, to the tree in bin `b`. */
CX_FN(void, cx_jt_tree_put, (cx_jtable* m, cx_usize size, cx_jt_order order, cx_u32 b, cx_i32 x));
/* Takes the node `z` out of the tree in bin `b`, which may become a list. */
CX_FN(void, cx_jt_tree_remove, (cx_jtable* m, cx_usize size, cx_u32 b, cx_i32 z));
CX_FN(void, cx_jt_reserve, (cx_jtable* m, cx_usize size, cx_jt_order order, cx_usize n));
CX_FN(void, cx_jt_free, (cx_jtable* m, cx_usize size));
CX_FN(cx_jtable, cx_jt_copy, (const cx_jtable* m, cx_usize size));
CX_FN(void, cx_jt_clear, (cx_jtable* m));
/* From now on, the order the keys go in: those there, in Java's order, then each new one last. */
CX_FN(void, cx_jt_keep_order, (cx_jtable* m, cx_usize size));
/* Java's order again. */
CX_FN(void, cx_jt_forget_order, (cx_jtable* m));
/* The node `x`, of a new key, last in the kept order, and the node `x` taken out of it. */
CX_FN(void, cx_jt_order_add, (cx_jtable* m, cx_i32 x));
CX_FN(void, cx_jt_order_drop, (cx_jtable* m, cx_i32 x));
/* Java's `String.compareTo`, by UTF-16 unit: -1, 0 or 1. */
CX_FN(int, cx_jt_str_order, (cx_str a, cx_str b));

/* The tables behind `OpenHashMap` and `OpenHashSet` (D107): fastutil's open hash tables, which
 * iterate in fastutil's order. A table is `n` slots, a power of two, found by linear probing from
 * the slot its key's mixed hash picks. An integer key of 0 marks an empty slot, so the key 0
 * itself is kept in slot `n`, past the others, and `zero` says whether it's there. Other keys
 * have a hash word per slot, 0 when it's empty. The compiler's table type starts with its slots
 * and those words, then this header; finding, adding, removing and rehashing are the compiler's,
 * for each key type, and the sizes fastutil picks are here, in calx_ohtable.c. */
typedef struct {
    cx_u32 n;         /* the slots, or 0 in a table made without a size, before its first use */
    cx_u32 mask;      /* n - 1 */
    cx_u32 len;       /* the keys */
    cx_u32 max_fill;  /* an insert that finds `len` at this rehashes */
    cx_u32 min_n;     /* the slots it was made with, which removing keys won't shrink it below */
    cx_f32 f;         /* the load factor */
    cx_bool zero;     /* integer keys: whether 0 is a key */
} cx_ohead;
/* `HashCommon.mix`: the hash an `int`, a `long` or an object's `hashCode` places a key by. */
CX_INLINE cx_u32 cx_oh_mix32(cx_i32 x) {
    cx_u32 h = (cx_u32)x * 0x9E3779B9u;
    return h ^ (h >> 16);
}
CX_INLINE cx_u32 cx_oh_mix64(cx_u64 x) {
    cx_u64 h = x * 0x9E3779B97F4A7C15ull;
    h ^= h >> 32;
    return (cx_u32)(h ^ (h >> 16));
}
/* What a slot of a key that isn't an integer keeps of its mixed hash: the 30 bits that place it
 * in any table, with the top bit set, so no full slot's word is 0. */
CX_INLINE cx_u32 cx_oh_tag(cx_u32 h) { return (h & 0x3FFFFFFFu) | 0x80000000u; }
/* fastutil's constructor: the header for `expected` keys at the load factor `f`. */
CX_FN(cx_ohead, cx_oh_new, (cx_usize expected, cx_f32 f, const char* at));
/* A table made without a size becomes fastutil's default one, for 16 keys at 0.75, when it's
 * first used. */
CX_INLINE void cx_oh_ready(cx_ohead* h) {
    if (__builtin_expect(!h->n, 0)) *h = (cx_ohead){ 32, 31, 0, 24, 32, 0.75f, 0 };
}
/* `HashCommon.arraySize` and `maxFill`. */
CX_FN(cx_u32, cx_oh_array_size, (cx_u64 expected, cx_f32 f));
CX_FN(cx_u32, cx_oh_max_fill, (cx_u32 n, cx_f32 f));
/* The slots `putAll` and `addAll` make room in before adding `c` keys. */
CX_FN(cx_u32, cx_oh_reserve_size, (const cx_ohead* h, cx_usize c));
/* The slots `trim()` shrinks the table to, or 0 when it stays. */
CX_FN(cx_u32, cx_oh_trim_size, (const cx_ohead* h));

CX_FN(cx_u64*, cx_plugin_set_interrupt_position, (cx_u64* position));
CX_FN(cx_u64*, cx_plugin_set_interrupt_timing, (cx_u64* timing));
CX_FN(cx_usize, cx_csv_count_rows, (const cx_u8* data, cx_usize len, cx_u8 d));

/* For std.csv.count_rows. Track whether a quote here would begin a field. After a closing
 * quote another quote reopens it, so a doubled quote keeps us in the same field. */
typedef struct {
    cx_usize rows;
    int quoted, can_quote, cr;
} cx_csv_scan;

CX_INLINE void cx_csv_scalar(cx_csv_scan* s, const cx_u8* data, cx_usize at, cx_usize end, cx_u8 d) {
    for (; at < end; at++) {
        cx_u8 c = data[at];
        int toggle = c == '"' && (s->quoted || s->can_quote);
        s->quoted ^= toggle;
        if (!s->quoted && (c == '\r' || (c == '\n' && !s->cr))) s->rows++;
        s->can_quote = toggle || c == d || c == '\n' || c == '\r';
        s->cr = c == '\r';
    }
}

CX_INLINE cx_usize cx_csv_finish(cx_csv_scan s, const cx_u8* data, cx_usize len) {
    /* An unterminated row counts, even if its last byte is a line break inside quotes. */
    return s.rows + (len && (s.quoted || (!s.cr && data[len - 1] != '\n')));
}

/* Raw LZ4 blocks and frame payloads. The compressor needs n + n/255 + 32 bytes.
 * The decoder reads at most history bytes before dst and writes at most room. */
CX_FN(cx_usize, cx_lz4_compress_block, (const cx_u8* src, cx_usize n, cx_u8* out));
CX_FN(cx_i64, cx_lz4_decode_block, (const cx_u8* in, cx_usize n, cx_u8* dst, cx_usize room, cx_usize history));

/* Bounds checks. */
CX_INLINE cx_usize cx_index(cx_usize i, cx_usize length, const char* at) {
    if (__builtin_expect(i >= length, 0)) cx_panic_index(i, length, at);
    return i;
}

/* Integer division (D55): division by zero panics, and MIN / -1 gives MIN, as in Java.
 * i8 and i16 divide as i32 and wrap back, so they can't overflow. */
#define CX_DIV_SMALL(T)                                                                  \
    CX_INLINE cx_##T cx_div_##T(cx_##T a, cx_##T b, const char* at) {                    \
        if (__builtin_expect(b == 0, 0)) cx_panic_div_zero(at);                          \
        return (cx_##T)((cx_i32)a / (cx_i32)b);                                          \
    }                                                                                    \
    CX_INLINE cx_##T cx_rem_##T(cx_##T a, cx_##T b, const char* at) {                    \
        if (__builtin_expect(b == 0, 0)) cx_panic_div_zero(at);                          \
        return (cx_##T)((cx_i32)a % (cx_i32)b);                                          \
    }
#define CX_DIV_SIGNED(T, U)                                                              \
    CX_INLINE cx_##T cx_div_##T(cx_##T a, cx_##T b, const char* at) {                    \
        if (__builtin_expect(b == 0, 0)) cx_panic_div_zero(at);                          \
        if (b == -1) return (cx_##T)((U)0 - (U)a);                                       \
        return a / b;                                                                    \
    }                                                                                    \
    CX_INLINE cx_##T cx_rem_##T(cx_##T a, cx_##T b, const char* at) {                    \
        if (__builtin_expect(b == 0, 0)) cx_panic_div_zero(at);                          \
        if (b == -1) return 0;                                                           \
        return a % b;                                                                    \
    }
#define CX_DIV_UNSIGNED(T)                                                               \
    CX_INLINE cx_##T cx_div_##T(cx_##T a, cx_##T b, const char* at) {                    \
        if (__builtin_expect(b == 0, 0)) cx_panic_div_zero(at);                          \
        return (cx_##T)(a / b);                                                          \
    }                                                                                    \
    CX_INLINE cx_##T cx_rem_##T(cx_##T a, cx_##T b, const char* at) {                    \
        if (__builtin_expect(b == 0, 0)) cx_panic_div_zero(at);                          \
        return (cx_##T)(a % b);                                                          \
    }
CX_DIV_SMALL(i8)
CX_DIV_SMALL(i16)
CX_DIV_SIGNED(i32, cx_u32)
CX_DIV_SIGNED(i64, cx_u64)
CX_DIV_UNSIGNED(u8)
CX_DIV_UNSIGNED(u16)
CX_DIV_UNSIGNED(u32)
CX_DIV_UNSIGNED(u64)
CX_DIV_UNSIGNED(usize)

/* Keep the emitted C (and std.build's code ID) independent of optimization level. */
#if defined(CX_DEBUG) || defined(__wasm__) || __SIZEOF_POINTER__ < 8
#define cx_rem_loop_u32 cx_rem_u32
#else
/* Many remainders by one unsigned divisor. For B = 2^32 and m = floor((B - 1) / d),
 * 1 <= B - m*d <= d. Thus n/d - n*m/B is in [0, n/B], strictly less than one.
 * The high half of n*m gives the quotient or one less. In the latter case r >= d.
 * Taking the unsigned minimum also handles r < d, where r - d wraps above r. */
CX_INLINE cx_u32 cx_rem_loop_u32(cx_u32 n, cx_u32 d, const char* at) {
    if (__builtin_expect(d == 0, 0)) cx_panic_div_zero(at);
    if (__builtin_constant_p(d)) return n % d;
    cx_u32 m = 0xffffffffu / d;
    /* When n fits in 16 bits, floor((n+1)*m/B) is exact. For d > 2^16 both
     * quotients are zero. Otherwise 0 < (n+1)*(B-m*d) <= B, which rounds
     * down to floor(n/d), even when n+1 is a multiple of d. */
    if (__builtin_constant_p(n <= 65535u) && n <= 65535u) {
        cx_u32 exact = (cx_u32)(((cx_u64)(n + 1) * m) >> 32);
        return n - exact * d;
    }
    cx_u32 q = (cx_u32)(((cx_u64)n * m) >> 32);
    cx_u32 r = n - q * d;
    return r - d < r ? r - d : r;
}
#endif

/* Java's Math.floorDiv and Math.floorMod. */
#define CX_FLOOR(T)                                                                      \
    CX_INLINE cx_##T cx_floor_div_##T(cx_##T a, cx_##T b, const char* at) {              \
        cx_##T q = cx_div_##T(a, b, at);                                                 \
        if ((a ^ b) < 0 && (cx_##T)(q * b) != a) q--;                                   \
        return q;                                                                        \
    }                                                                                    \
    CX_INLINE cx_##T cx_floor_mod_##T(cx_##T a, cx_##T b, const char* at) {              \
        cx_##T r = cx_rem_##T(a, b, at);                                                 \
        if ((r ^ b) < 0 && r != 0) r = (cx_##T)(r + b);                                  \
        return r;                                                                        \
    }
CX_FLOOR(i8)
CX_FLOOR(i16)
CX_FLOOR(i32)
CX_FLOOR(i64)

/* A vectorized Arm64 conversion can round a 64-bit integer to double, then to float.
 * Above 2^53, keep the high 52 bits and fold the low 12 into a sticky bit. The result
 * fits exactly in a double, and stays on the same side of every float midpoint. */
CX_INLINE cx_f32 cx_u64_to_f32(cx_u64 x) {
#if defined(__aarch64__) || defined(_M_ARM64)
    if (x >= (1ULL << 53) && (x & 4095ULL)) x = (x & ~4095ULL) | 2048ULL;
#endif
    return (cx_f32)x;
}
CX_INLINE cx_f32 cx_i64_to_f32(cx_i64 x) {
#if defined(__aarch64__) || defined(_M_ARM64)
    return x < 0 ? -cx_u64_to_f32(0ULL - (cx_u64)x) : cx_u64_to_f32((cx_u64)x);
#else
    return (cx_f32)x;
#endif
}

/* Java's float-to-integer casts: clamp to the range, and NaN gives 0. Kept cold and out of line
 * so hot x86 loops stay cvttsd2si + cmp + je without inlining NaN/Inf range checks everywhere. */
static __attribute__((cold, noinline, nodebug, const)) cx_i32 cx_f64_to_i32_clamp(cx_f64 d) {
    if (d != d) return 0;
    if (d >= 2147483647.0) return 2147483647;
    if (d <= -2147483648.0) return -2147483647 - 1;
    return (cx_i32)d;
}
static __attribute__((cold, noinline, nodebug, const)) cx_i64 cx_f64_to_i64_clamp(cx_f64 d) {
    if (d != d) return 0;
    if (d >= 9223372036854775807.0) return 9223372036854775807LL;
    if (d <= -9223372036854775808.0) return -9223372036854775807LL - 1;
    return (cx_i64)d;
}
static __attribute__((cold, noinline, nodebug, const)) cx_i32 cx_f32_to_i32_clamp(cx_f32 f) {
    if (f != f) return 0;
    if (f >= 2147483648.0f) return 2147483647;
    if (f <= -2147483648.0f) return -2147483647 - 1;
    return (cx_i32)f;
}
static __attribute__((cold, noinline, nodebug, const)) cx_i64 cx_f32_to_i64_clamp(cx_f32 f) {
    if (f != f) return 0;
    if (f >= 9223372036854775808.0f) return 9223372036854775807LL;
    if (f <= -9223372036854775808.0f) return -9223372036854775807LL - 1;
    return (cx_i64)f;
}
#if defined(__x86_64__)
/* x86's truncating conversions give the type's MIN for NaN and for anything out of range, so one
 * test of the result finds every case that needs clamping: one compare instead of three. */
typedef double cx_v2df __attribute__((vector_size(16)));
typedef float cx_v4sf __attribute__((vector_size(16)));
CX_INLINE cx_i32 cx_f64_to_i32(cx_f64 d) {
    /* Branchless IEEE-754 clamping lets LLVM auto-vectorize loops with float-to-i32 casts
     * (e.g. floor) into vcvttpd2dq/vminpd/vmaxpd while keeping exact Java semantics. Both bounds
     * (2147483647.0 and -2147483648.0) are exact in f64. */
    cx_f64 c = d;
    if (c > 2147483647.0) c = 2147483647.0;
    if (c < -2147483648.0) c = -2147483648.0;
    c = (c == c) ? c : 0.0;
    return (cx_i32)c;
}
CX_INLINE cx_i64 cx_f64_to_i64(cx_f64 d) {
    cx_i64 r = __builtin_ia32_cvttsd2si64((cx_v2df){d, 0.0});
    if (__builtin_expect(r == -9223372036854775807LL - 1, 0)) return cx_f64_to_i64_clamp(d);
    return r;
}
CX_INLINE cx_i32 cx_f32_to_i32(cx_f32 f) {
    return cx_f64_to_i32((cx_f64)f);
}
CX_INLINE cx_i64 cx_f32_to_i64(cx_f32 f) {
    cx_i64 r = __builtin_ia32_cvttss2si64((cx_v4sf){f, 0.0f, 0.0f, 0.0f});
    if (__builtin_expect(r == -9223372036854775807LL - 1, 0)) return cx_f32_to_i64_clamp(f);
    return r;
}
#elif defined(__aarch64__)
/* AArch64's fcvtzs saturates and gives 0 for NaN, as Java's casts do, so each is one instruction
 * with no test (CLX-274). clang's builtins, which arm_neon.h wraps, fold constants and vectorize,
 * without that header in every build. An f32 widens to an f64 exactly, and an f64 that's out of
 * i32's range is out of it saturated to i64 too. */
CX_INLINE cx_i64 cx_f64_to_i64(cx_f64 d) { return (cx_i64)__builtin_neon_vcvtd_s64_f64(d); }
CX_INLINE cx_i32 cx_f64_to_i32(cx_f64 d) {
    cx_i64 r = (cx_i64)__builtin_neon_vcvtd_s64_f64(d);
    return r < -2147483647 - 1 ? -2147483647 - 1 : r > 2147483647 ? 2147483647 : (cx_i32)r;
}
CX_INLINE cx_i32 cx_f32_to_i32(cx_f32 f) { return (cx_i32)__builtin_neon_vcvts_s32_f32(f); }
CX_INLINE cx_i64 cx_f32_to_i64(cx_f32 f) { return (cx_i64)__builtin_neon_vcvtd_s64_f64((cx_f64)f); }
#else
CX_INLINE cx_i32 cx_f64_to_i32(cx_f64 d) { return cx_f64_to_i32_clamp(d); }
CX_INLINE cx_i64 cx_f64_to_i64(cx_f64 d) { return cx_f64_to_i64_clamp(d); }
CX_INLINE cx_i32 cx_f32_to_i32(cx_f32 f) { return cx_f32_to_i32_clamp(f); }
CX_INLINE cx_i64 cx_f32_to_i64(cx_f32 f) { return cx_f32_to_i64_clamp(f); }
#endif

/* Java's Math.round: the nearest integer, with halves rounded up, clamped as a cast is. x - floor(x)
 * is exact, except just below 0, where it can round up to 1, which still rounds to 0 as it should. */
CX_INLINE cx_i64 cx_round_f64(cx_f64 d) {
    cx_f64 f = __builtin_floor(d);
    return cx_f64_to_i64(d - f >= 0.5 ? f + 1.0 : f);
}
CX_INLINE cx_i32 cx_round_f32(cx_f32 x) {
    cx_f32 f = __builtin_floorf(x);
    return cx_f32_to_i32(x - f >= 0.5f ? f + 1.0f : f);
}

/* abs, min and max. Integer abs wraps, so abs(MIN) is MIN, as in Java. */
#define CX_INT_MINMAX(T)                                                                 \
    CX_INLINE cx_##T cx_min_##T(cx_##T a, cx_##T b) { return a <= b ? a : b; }           \
    CX_INLINE cx_##T cx_max_##T(cx_##T a, cx_##T b) { return a >= b ? a : b; }
#define CX_INT_ABS(T, U)                                                                 \
    CX_INLINE cx_##T cx_abs_##T(cx_##T a) { return (cx_##T)(a < 0 ? (U)0 - (U)a : (U)a); }
CX_INT_MINMAX(i8)
CX_INT_MINMAX(i16)
CX_INT_MINMAX(i32)
CX_INT_MINMAX(i64)
CX_INT_MINMAX(u8)
CX_INT_MINMAX(u16)
CX_INT_MINMAX(u32)
CX_INT_MINMAX(u64)
CX_INT_MINMAX(usize)
CX_INT_ABS(i8, cx_u32)
CX_INT_ABS(i16, cx_u32)
CX_INT_ABS(i32, cx_u32)
CX_INT_ABS(i64, cx_u64)

/* Java's Math.min and Math.max on floats: NaN if either is NaN, and -0.0 is less than 0.0. Those
 * are IEEE 754-2019's minimum and maximum, which clang gives without a branch: on x86-64-v3 six
 * instructions, fewer against a constant, where the tests below took three branches (CLX-217). */
#if defined(__has_builtin)
#if __has_builtin(__builtin_elementwise_minimum) && __has_builtin(__builtin_elementwise_maximum)
#define CX_FLOAT_MINMAX_BUILTIN 1
#endif
#endif
/* clang 21 fails to compile them for 32-bit Arm ("Cannot select"), and clang 23 does (CLX-936). */
#if defined(CX_FLOAT_MINMAX_BUILTIN) && !(defined(__arm__) && __clang_major__ < 23)
#define CX_FLOAT_MINMAX(T, SIGNBIT)                                                                       \
    CX_INLINE cx_##T cx_min_##T(cx_##T a, cx_##T b) { return __builtin_elementwise_minimum(a, b); } \
    CX_INLINE cx_##T cx_max_##T(cx_##T a, cx_##T b) { return __builtin_elementwise_maximum(a, b); }
#else
#define CX_FLOAT_MINMAX(T, SIGNBIT)                                                      \
    CX_INLINE cx_##T cx_min_##T(cx_##T a, cx_##T b) {                                    \
        if (a != a) return a;                                                            \
        if (b != b) return b;                                                            \
        if (a == b) return SIGNBIT(a) ? a : b;                                           \
        return a < b ? a : b;                                                            \
    }                                                                                    \
    CX_INLINE cx_##T cx_max_##T(cx_##T a, cx_##T b) {                                    \
        if (a != a) return a;                                                            \
        if (b != b) return b;                                                            \
        if (a == b) return SIGNBIT(a) ? b : a;                                           \
        return a > b ? a : b;                                                            \
    }
#endif
CX_FLOAT_MINMAX(f32, __builtin_signbit)
CX_FLOAT_MINMAX(f64, __builtin_signbit)
CX_INLINE cx_f32 cx_abs_f32(cx_f32 a) { return __builtin_fabsf(a); }
CX_INLINE cx_f64 cx_abs_f64(cx_f64 a) { return __builtin_fabs(a); }
/* Java's `Double.compare` and `Float.compare`, a total order: -0.0 comes before 0.0, and NaN after
 * everything, equal to itself. Every NaN is made the same, and a negative value's bits but the
 * sign are flipped, so the bits order as a signed integer as the values do, -0.0 first. With no
 * branches, since a sort of random values would mispredict half of them (CLX-292). */
#define CX_TOTAL_CMP(T, I, U, NAN_BITS, TOP)               \
    CX_INLINE int cx_total_cmp_##T(cx_##T a, cx_##T b) {   \
        I x, y;                                            \
        __builtin_memcpy(&x, &a, sizeof x);                \
        __builtin_memcpy(&y, &b, sizeof y);                \
        x = a != a ? (I)(U)NAN_BITS : x;                   \
        y = b != b ? (I)(U)NAN_BITS : y;                   \
        x ^= (I)((U)(x >> TOP) >> 1);                      \
        y ^= (I)((U)(y >> TOP) >> 1);                      \
        return (x > y) - (x < y);                          \
    }
CX_TOTAL_CMP(f32, cx_i32, cx_u32, 0x7fc00000u, 31)
CX_TOTAL_CMP(f64, cx_i64, cx_u64, 0x7ff8000000000000ull, 63)

/* Explicit portable SIMD vector types (CLX-710). Lowered through clang's ext_vector_type and
 * built-ins with zero system headers, keeping -ffp-contract=off for bit-exact IEEE-754 floats. */
typedef cx_f32 cx_f32x4  __attribute__((ext_vector_type(4)));
typedef cx_f32 cx_f32x8  __attribute__((ext_vector_type(8)));
typedef cx_f64 cx_f64x2  __attribute__((ext_vector_type(2)));
typedef cx_f64 cx_f64x4  __attribute__((ext_vector_type(4)));
typedef cx_i32 cx_i32x4  __attribute__((ext_vector_type(4)));
typedef cx_i32 cx_i32x8  __attribute__((ext_vector_type(8)));
typedef cx_u32 cx_u32x4  __attribute__((ext_vector_type(4)));
typedef cx_u32 cx_u32x8  __attribute__((ext_vector_type(8)));
typedef cx_i64 cx_i64x2  __attribute__((ext_vector_type(2)));
typedef cx_i64 cx_i64x4  __attribute__((ext_vector_type(4)));
typedef cx_u64 cx_u64x2  __attribute__((ext_vector_type(2)));
typedef cx_u64 cx_u64x4  __attribute__((ext_vector_type(4)));
typedef cx_i16 cx_i16x8  __attribute__((ext_vector_type(8)));
typedef cx_i16 cx_i16x16 __attribute__((ext_vector_type(16)));
typedef cx_u16 cx_u16x8  __attribute__((ext_vector_type(8)));
typedef cx_u16 cx_u16x16 __attribute__((ext_vector_type(16)));
typedef cx_i8  cx_i8x16  __attribute__((ext_vector_type(16)));
typedef cx_i8  cx_i8x32  __attribute__((ext_vector_type(32)));
typedef cx_u8  cx_u8x16  __attribute__((ext_vector_type(16)));
typedef cx_u8  cx_u8x32  __attribute__((ext_vector_type(32)));

typedef char cx_v16c __attribute__((vector_size(16)));
typedef char cx_v32c __attribute__((vector_size(32)));

#define CX_SIMD_MEM(V, E)                                                      \
    CX_INLINE cx_##V cx_simd_load_##V(const cx_##E* p) {                       \
        cx_##V r;                                                              \
        __builtin_memcpy(&r, p, sizeof r);                                     \
        return r;                                                              \
    }                                                                          \
    CX_INLINE void cx_simd_store_##V(cx_##E* p, cx_##V v) {                    \
        __builtin_memcpy(p, &v, sizeof v);                                     \
    }

CX_SIMD_MEM(f32x4, f32) CX_SIMD_MEM(f32x8, f32)
CX_SIMD_MEM(f64x2, f64) CX_SIMD_MEM(f64x4, f64)
CX_SIMD_MEM(i32x4, i32) CX_SIMD_MEM(i32x8, i32)
CX_SIMD_MEM(u32x4, u32) CX_SIMD_MEM(u32x8, u32)
CX_SIMD_MEM(i64x2, i64) CX_SIMD_MEM(i64x4, i64)
CX_SIMD_MEM(u64x2, u64) CX_SIMD_MEM(u64x4, u64)
CX_SIMD_MEM(i16x8, i16) CX_SIMD_MEM(i16x16, i16)
CX_SIMD_MEM(u16x8, u16) CX_SIMD_MEM(u16x16, u16)
CX_SIMD_MEM(i8x16, i8)  CX_SIMD_MEM(i8x32, i8)
CX_SIMD_MEM(u8x16, u8)  CX_SIMD_MEM(u8x32, u8)

#ifdef CX_FLOAT_MINMAX_BUILTIN
#define CX_SIMD_FLOAT_MINMAX(V, E, N)                                                                   \
    CX_INLINE cx_##V cx_simd_min_##V(cx_##V a, cx_##V b) { return __builtin_elementwise_minimum(a, b); } \
    CX_INLINE cx_##V cx_simd_max_##V(cx_##V a, cx_##V b) { return __builtin_elementwise_maximum(a, b); }
#else
#define CX_SIMD_FLOAT_MINMAX(V, E, N)                              \
    CX_INLINE cx_##V cx_simd_min_##V(cx_##V a, cx_##V b) {         \
        cx_##V out = (cx_##V)(0);                                  \
        for (int i = 0; i < N; i++) out[i] = cx_min_##E(a[i], b[i]); \
        return out;                                                \
    }                                                              \
    CX_INLINE cx_##V cx_simd_max_##V(cx_##V a, cx_##V b) {         \
        cx_##V out = (cx_##V)(0);                                  \
        for (int i = 0; i < N; i++) out[i] = cx_max_##E(a[i], b[i]); \
        return out;                                                \
    }
#endif
CX_SIMD_FLOAT_MINMAX(f32x4, f32, 4)
CX_SIMD_FLOAT_MINMAX(f32x8, f32, 8)
CX_SIMD_FLOAT_MINMAX(f64x2, f64, 2)
CX_SIMD_FLOAT_MINMAX(f64x4, f64, 4)

CX_INLINE cx_u32 cx_simd_movemask_f32x4(cx_f32x4 v) {
#ifdef __SSE2__
    return (cx_u32)__builtin_ia32_movmskps(v);
#else
    cx_i32x4 b; __builtin_memcpy(&b, &v, 16);
    cx_u32 m = 0;
    for (int i = 0; i < 4; i++) m |= ((cx_u32)(b[i] < 0)) << i;
    return m;
#endif
}
CX_INLINE cx_u32 cx_simd_movemask_f32x8(cx_f32x8 v) {
#ifdef __AVX__
    return (cx_u32)__builtin_ia32_movmskps256(v);
#elif defined(__SSE2__)
    cx_f32x4 lo = __builtin_shufflevector(v, v, 0, 1, 2, 3);
    cx_f32x4 hi = __builtin_shufflevector(v, v, 4, 5, 6, 7);
    return (cx_u32)__builtin_ia32_movmskps(lo) | ((cx_u32)__builtin_ia32_movmskps(hi) << 4);
#else
    cx_i32x8 b; __builtin_memcpy(&b, &v, 32);
    cx_u32 m = 0;
    for (int i = 0; i < 8; i++) m |= ((cx_u32)(b[i] < 0)) << i;
    return m;
#endif
}
CX_INLINE cx_u32 cx_simd_movemask_f64x2(cx_f64x2 v) {
#ifdef __SSE2__
    return (cx_u32)__builtin_ia32_movmskpd(v);
#else
    cx_i64x2 b; __builtin_memcpy(&b, &v, 16);
    return ((cx_u32)(b[0] < 0)) | (((cx_u32)(b[1] < 0)) << 1);
#endif
}
CX_INLINE cx_u32 cx_simd_movemask_f64x4(cx_f64x4 v) {
#ifdef __AVX__
    return (cx_u32)__builtin_ia32_movmskpd256(v);
#elif defined(__SSE2__)
    cx_f64x2 lo = __builtin_shufflevector(v, v, 0, 1);
    cx_f64x2 hi = __builtin_shufflevector(v, v, 2, 3);
    return (cx_u32)__builtin_ia32_movmskpd(lo) | ((cx_u32)__builtin_ia32_movmskpd(hi) << 2);
#else
    cx_i64x4 b; __builtin_memcpy(&b, &v, 32);
    cx_u32 m = 0;
    for (int i = 0; i < 4; i++) m |= ((cx_u32)(b[i] < 0)) << i;
    return m;
#endif
}
CX_INLINE cx_u32 cx_simd_movemask_i32x4(cx_i32x4 v) {
    cx_f32x4 f; __builtin_memcpy(&f, &v, 16); return cx_simd_movemask_f32x4(f);
}
CX_INLINE cx_u32 cx_simd_movemask_u32x4(cx_u32x4 v) {
    cx_f32x4 f; __builtin_memcpy(&f, &v, 16); return cx_simd_movemask_f32x4(f);
}
CX_INLINE cx_u32 cx_simd_movemask_i32x8(cx_i32x8 v) {
    cx_f32x8 f; __builtin_memcpy(&f, &v, 32); return cx_simd_movemask_f32x8(f);
}
CX_INLINE cx_u32 cx_simd_movemask_u32x8(cx_u32x8 v) {
    cx_f32x8 f; __builtin_memcpy(&f, &v, 32); return cx_simd_movemask_f32x8(f);
}
CX_INLINE cx_u32 cx_simd_movemask_i64x2(cx_i64x2 v) {
    cx_f64x2 f; __builtin_memcpy(&f, &v, 16); return cx_simd_movemask_f64x2(f);
}
CX_INLINE cx_u32 cx_simd_movemask_u64x2(cx_u64x2 v) {
    cx_f64x2 f; __builtin_memcpy(&f, &v, 16); return cx_simd_movemask_f64x2(f);
}
CX_INLINE cx_u32 cx_simd_movemask_i64x4(cx_i64x4 v) {
    cx_f64x4 f; __builtin_memcpy(&f, &v, 32); return cx_simd_movemask_f64x4(f);
}
CX_INLINE cx_u32 cx_simd_movemask_u64x4(cx_u64x4 v) {
    cx_f64x4 f; __builtin_memcpy(&f, &v, 32); return cx_simd_movemask_f64x4(f);
}
CX_INLINE cx_u32 cx_simd_movemask_i8x16(cx_i8x16 v) {
#ifdef __SSE2__
    cx_v16c c; __builtin_memcpy(&c, &v, 16);
    return (cx_u32)__builtin_ia32_pmovmskb128(c);
#else
    cx_u32 m = 0;
    for (int i = 0; i < 16; i++) m |= ((cx_u32)(v[i] < 0)) << i;
    return m;
#endif
}
CX_INLINE cx_u32 cx_simd_movemask_u8x16(cx_u8x16 v) {
    cx_i8x16 s; __builtin_memcpy(&s, &v, 16); return cx_simd_movemask_i8x16(s);
}
CX_INLINE cx_u32 cx_simd_movemask_i8x32(cx_i8x32 v) {
#ifdef __AVX2__
    cx_v32c c; __builtin_memcpy(&c, &v, 32);
    return (cx_u32)__builtin_ia32_pmovmskb256(c);
#elif defined(__SSE2__)
    cx_i8x16 lo = __builtin_shufflevector(v, v, 0,1,2,3,4,5,6,7,8,9,10,11,12,13,14,15);
    cx_i8x16 hi = __builtin_shufflevector(v, v, 16,17,18,19,20,21,22,23,24,25,26,27,28,29,30,31);
    return cx_simd_movemask_i8x16(lo) | (cx_simd_movemask_i8x16(hi) << 16);
#else
    cx_u32 m = 0;
    for (int i = 0; i < 32; i++) m |= ((cx_u32)(v[i] < 0)) << i;
    return m;
#endif
}
CX_INLINE cx_u32 cx_simd_movemask_u8x32(cx_u8x32 v) {
    cx_i8x32 s; __builtin_memcpy(&s, &v, 32); return cx_simd_movemask_i8x32(s);
}
CX_INLINE cx_u32 cx_simd_movemask_i16x8(cx_i16x8 v) {
    cx_u32 m = 0;
    for (int i = 0; i < 8; i++) m |= ((cx_u32)(v[i] < 0)) << i;
    return m;
}
CX_INLINE cx_u32 cx_simd_movemask_u16x8(cx_u16x8 v) {
    cx_i16x8 s; __builtin_memcpy(&s, &v, 16); return cx_simd_movemask_i16x8(s);
}
CX_INLINE cx_u32 cx_simd_movemask_i16x16(cx_i16x16 v) {
    cx_u32 m = 0;
    for (int i = 0; i < 16; i++) m |= ((cx_u32)(v[i] < 0)) << i;
    return m;
}
CX_INLINE cx_u32 cx_simd_movemask_u16x16(cx_u16x16 v) {
    cx_i16x16 s; __builtin_memcpy(&s, &v, 32); return cx_simd_movemask_i16x16(s);
}

CX_INLINE cx_i32x4 cx_simd_madd_i16x8(cx_i16x8 a, cx_i16x8 b) {
#ifdef __SSE2__
    return __builtin_ia32_pmaddwd128(a, b);
#else
    cx_i32x4 r;
    for (int i = 0; i < 4; i++) r[i] = (cx_i32)a[2 * i] * (cx_i32)b[2 * i] + (cx_i32)a[2 * i + 1] * (cx_i32)b[2 * i + 1];
    return r;
#endif
}
CX_INLINE cx_i32x8 cx_simd_madd_i16x16(cx_i16x16 a, cx_i16x16 b) {
#ifdef __AVX2__
    return __builtin_ia32_pmaddwd256(a, b);
#elif defined(__SSE2__)
    cx_i16x8 a0 = __builtin_shufflevector(a, a, 0,1,2,3,4,5,6,7);
    cx_i16x8 a1 = __builtin_shufflevector(a, a, 8,9,10,11,12,13,14,15);
    cx_i16x8 b0 = __builtin_shufflevector(b, b, 0,1,2,3,4,5,6,7);
    cx_i16x8 b1 = __builtin_shufflevector(b, b, 8,9,10,11,12,13,14,15);
    cx_i32x4 r0 = __builtin_ia32_pmaddwd128(a0, b0);
    cx_i32x4 r1 = __builtin_ia32_pmaddwd128(a1, b1);
    return __builtin_shufflevector(r0, r1, 0,1,2,3,4,5,6,7);
#else
    cx_i32x8 r;
    for (int i = 0; i < 8; i++) r[i] = (cx_i32)a[2 * i] * (cx_i32)b[2 * i] + (cx_i32)a[2 * i + 1] * (cx_i32)b[2 * i + 1];
    return r;
#endif
}

CX_INLINE cx_f32x8 cx_simd_permute_f32x8(cx_f32x8 a, cx_i32x8 idx) {
#ifdef __AVX2__
    return __builtin_ia32_permvarsf256(a, idx);
#else
    cx_f32x8 r;
    for (int i = 0; i < 8; i++) r[i] = a[idx[i] & 7];
    return r;
#endif
}
CX_INLINE cx_i32x8 cx_simd_permute_i32x8(cx_i32x8 a, cx_i32x8 idx) {
    cx_f32x8 f; __builtin_memcpy(&f, &a, 32);
    f = cx_simd_permute_f32x8(f, idx);
    cx_i32x8 r; __builtin_memcpy(&r, &f, 32);
    return r;
}
CX_INLINE cx_u32x8 cx_simd_permute_u32x8(cx_u32x8 a, cx_i32x8 idx) {
    cx_f32x8 f; __builtin_memcpy(&f, &a, 32);
    f = cx_simd_permute_f32x8(f, idx);
    cx_u32x8 r; __builtin_memcpy(&r, &f, 32);
    return r;
}

CX_INLINE cx_i32x8 cx_simd_load_u8_i32x8(const cx_u8* p) {
    typedef cx_u8 cx_u8x8 __attribute__((ext_vector_type(8)));
    cx_u8x8 v;
    __builtin_memcpy(&v, p, 8);
    return __builtin_convertvector(v, cx_i32x8);
}
CX_INLINE cx_i32x4 cx_simd_load_u8_i32x4(const cx_u8* p) {
    typedef cx_u8 cx_u8x4 __attribute__((ext_vector_type(4)));
    cx_u8x4 v;
    __builtin_memcpy(&v, p, 4);
    return __builtin_convertvector(v, cx_i32x4);
}
CX_INLINE cx_i32x8 cx_simd_from_u64_bytes_i32x8(cx_u64 bits) {
    typedef cx_u8 cx_u8x8 __attribute__((ext_vector_type(8)));
    cx_u8x8 v;
    __builtin_memcpy(&v, &bits, 8);
    return __builtin_convertvector(v, cx_i32x8);
}
CX_INLINE cx_i32x4 cx_simd_from_u32_bytes_i32x4(cx_u32 bits) {
    typedef cx_u8 cx_u8x4 __attribute__((ext_vector_type(4)));
    cx_u8x4 v;
    __builtin_memcpy(&v, &bits, 4);
    return __builtin_convertvector(v, cx_i32x4);
}
CX_INLINE cx_i16x16 cx_simd_load_u8_i16x16(const cx_u8* p) {
    cx_u8x16 v;
    __builtin_memcpy(&v, p, 16);
    return __builtin_convertvector(v, cx_i16x16);
}
CX_INLINE cx_i16x8 cx_simd_load_u8_i16x8(const cx_u8* p) {
    typedef cx_u8 cx_u8x8 __attribute__((ext_vector_type(8)));
    cx_u8x8 v;
    __builtin_memcpy(&v, p, 8);
    return __builtin_convertvector(v, cx_i16x8);
}

#endif
