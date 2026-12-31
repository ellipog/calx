/* Internal declarations shared between calx_rt.c and calx_rt_par.c.
 * Splitting parallel-for / panic-catch / plugin-binding into calx_rt_par.c lets the core
 * runtime compile in parallel and keeps cold/callback runtime code out of ThinLTO bitcode. */
#ifndef CALX_RT_INTERNAL_H
#define CALX_RT_INTERNAL_H

#include "calx_rt.h"
#include <stddef.h>
#include <stdint.h>

#if defined(__arm__)
/* Walking the stack on 32-bit Arm Linux (calx_armv7.c). */
extern CX_THREAD_LOCAL uintptr_t cx_stopped_at;
void cx_stack_bounds(uintptr_t* low, uintptr_t* high);
int cx_walk_frames(const uintptr_t* fp, uintptr_t low, uintptr_t high, void** frames, int cap);
int cx_backtrace(void** frames, int cap);
#endif

#if defined(__linux__)
/* `getrandom`, or on Linux before 3.17, which hasn't got it, `/dev/urandom` (calx_rt_sys.c). */
long cx_linux_random(void* to, size_t n);
#endif

#ifndef _WIN32
/* Whether `uid`, as the system gave it, is one user's, and 0 if `dir` is a folder of this program's
 * user that others can't use, or else what's wrong, as errno has it (calx_rt_sys.c). */
int cx_is_one_user(unsigned uid);
int cx_own_folder(const char* dir);
#endif

#define CTX_FRAMES 16
#define CTX_TEXT 64
#define CTX_VALUES 4
#define CTX_LIST 32
#define NAME_CAP CX_NAME_CAP
#define CAP_AT 256
#define CAP_MESSAGE 4096
#define CAP_TRACE 16384
#define TRACE_SEG_MAX 128
#define TRACE_SEG_LIMIT 64

typedef struct {
    char* buf;
    size_t cap;
    size_t* len;
} cx_rt_sym_out_t;
extern CX_THREAD_LOCAL cx_rt_sym_out_t cx_rt_sym_out;

typedef cx_ctx_frame ctx_frame;
typedef cx_ctx_list ctx_list;

typedef struct ctx_stack {
    cx_u32 depth;
    cx_u32 outer_depth;
    const struct ctx_stack* outer;
    ctx_frame f[CTX_FRAMES];
} ctx_stack;

typedef struct {
    void** frames;
    cx_u32 count;
    int mode;
    int ending;
} trace_seg;

typedef struct panic_capture {
    int part;
    int quiet;
    size_t message_len, trace_len;
    char at[CAP_AT];
    char message[CAP_MESSAGE];
    char trace[CAP_TRACE];
    char thread[NAME_CAP];
    ctx_list context;
    trace_seg* segs;
    cx_u32 seg_count, seg_cap;
} panic_capture;

/* Defined in calx_rt.c */
extern CX_THREAD_LOCAL int cx_rt_to_stderr;
extern CX_THREAD_LOCAL cx_String* cx_rt_fmt_to;
extern CX_THREAD_LOCAL int cx_rt_par_buffered;
extern CX_THREAD_LOCAL int cx_rt_par_depth;
extern CX_THREAD_LOCAL const cx_u32* cx_plugin_interrupt;
extern CX_THREAD_LOCAL cx_u64 cx_plugin_poll_count;
extern CX_THREAD_LOCAL cx_u64 cx_plugin_poll_target;
extern CX_THREAD_LOCAL cx_u64* cx_rt_plugin_poll_result;
extern CX_THREAD_LOCAL cx_u64* cx_rt_host_poll_position;
extern CX_THREAD_LOCAL cx_u64* cx_rt_host_interrupt_timing;
extern CX_THREAD_LOCAL cx_u64* cx_rt_plugin_interrupt_timing;
extern CX_THREAD_LOCAL cx_i64 cx_rt_fuel_given;
extern CX_THREAD_LOCAL cx_i64 cx_rt_fuel_reserved;
extern CX_THREAD_LOCAL int cx_rt_fuel_ran_out;
extern CX_THREAD_LOCAL int cx_rt_fuel_disarmed;
extern CX_THREAD_LOCAL cx_i64 cx_rt_fuel_saved;
extern CX_THREAD_LOCAL int cx_rt_out_held;
extern CX_THREAD_LOCAL panic_capture* cx_rt_panic_cap;
extern CX_THREAD_LOCAL char cx_rt_thread_name[NAME_CAP];
extern CX_THREAD_LOCAL int cx_rt_par_service;
extern CX_THREAD_LOCAL int cx_rt_main_thread;
extern CX_THREAD_LOCAL ctx_stack cx_rt_my_ctx;
extern int cx_rt_rt_state;
extern int cx_rt_catch_ever;
#ifdef _WIN32
extern cx_u64 cx_rt_counter_hz;
#endif
#ifndef CX_STATICLIB
extern int cx_rt_hook_armed;
extern panic_capture cx_rt_hook_rec;
extern CX_THREAD_LOCAL int cx_rt_panic_how;
int cx_rt_hook_claim(void);
CX_COLD void cx_rt_hook_panic_end(void);
#else
extern int cx_rt_init_lock;
extern cx_u32 cx_rt_lib_runs;
extern cx_u32 cx_rt_lib_stopped;
extern CX_THREAD_LOCAL cx_u32 cx_rt_lib_my_run;
extern int cx_rt_lib_ever_panicked;
void cx_rt_lib_tell_threads(void);
void cx_rt_term_disarm(void);
void cx_rt_par_end_main(void);
#ifdef _WIN32
int cx_rt_os_ending(void);
#endif
#endif

int cx_rt_flush_out(void);
void cx_rt_poll_later(void);
void cx_rt_out_bytes(const void* p, size_t n);
void cx_rt_err_bytes(const void* p, size_t n);
void cx_rt_take_exit(void);
CX_COLD void cx_rt_overflow_panic(void);
void cx_rt_panic_text(const char* s);
CX_COLD void cx_rt_refuse_call(const char* name, int state);
void cx_rt_ctx_collect(ctx_list* out);
void cx_rt_ctx_lines(void (*text)(const char*), const ctx_list* l);
void cx_rt_name_default(const char* prefix, cx_u64 n);
void cx_rt_cap_text(char* to, size_t cap, size_t* len, const void* p, size_t n);
void cx_rt_cap_clear_segs(panic_capture* c);
void cx_rt_cap_free(panic_capture* c);
void cx_rt_cap_add_frames(panic_capture* c, void* const* frames, cx_u32 count, int mode, int ending);
void cx_rt_cap_capture_trace(panic_capture* c, int mode, int ending);
void cx_rt_sym_emit(const char* s);
void cx_rt_cap_symbolize(panic_capture* c);
void cx_rt_cap_start(panic_capture* c, const char* at);
panic_capture* cx_rt_cap_new(const char* at);
cx_usize cx_rt_stack_end(void);
__attribute__((noreturn)) void cx_rt_end_now(int status);
#define CX_PLUGIN_STACK_ROOM ((cx_usize)512 << 10)
extern CX_THREAD_LOCAL void* cx_ph_cur;
#ifdef CX_PLUGIN
extern CX_THREAD_LOCAL cx_u64 cx_ph_owner;
void cx_ph_abandon(void* before);
void cx_ph_reclaim(cx_u64 owner);
#endif
int cx_ph_mine(const void* p);
int cx_ph_enter(cx_u64 heap);
void cx_ph_leave(cx_u64 heap, int reset);
void cx_ph_range(cx_usize* lo, cx_usize* span, cx_usize* limit);
void* cx_ph_lend(cx_usize n);
void* cx_ph_relend(void* p, cx_usize old, cx_usize n, cx_usize keep);

/* Defined in calx_rt_par.c */
void cx_rt_par_write(int stream, const void* p, size_t n);
CX_COLD void cx_rt_par_panicked(void);
#ifdef CX_STATICLIB
CX_COLD void cx_rt_lib_give_up(const char* at, const char* why);
void cx_rt_lib_forget_panic(void);
#endif
void cx_rt_lib_panic_begin(const char* at);
CX_COLD void cx_rt_lib_finish(void);
void cx_rt_lib_trace_begin(void);
int cx_rt_catch_takes(void);
int cx_rt_catch_here(void);
CX_COLD void cx_rt_catch_fatal_end(void);
void cx_rt_catch_overflow(uintptr_t pc, void* context);
int cx_rt_catch_return(void* context);
const ctx_list* cx_rt_catch_context(void);

#endif /* CALX_RT_INTERNAL_H */
