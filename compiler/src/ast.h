// The syntax tree. Every node lives in the arena; children are pointers or slices into it.
#pragma once

#include "common.h"
#include "lexer.h"

namespace calx {

struct Expr;
struct Stmt;
struct Type;
struct Pattern;
struct TypeExpr;
struct Module;
struct Block;
struct Item;
struct Local;

// `a.b.c`: a dotted name, resolved by the checker.
struct Path {
    Slice<Name> parts;
    Span span;
};

// ---------------------------------------------------------------------------------------------
// Types as written.

enum class ParamMode : std::uint8_t { read, mut, own };

enum class TypeExprKind : std::uint8_t {
    named,     // `i32`, `Point`, `List<T>`, `std.c.int`
    optional,  // `T?`
    array,     // `[T; N]`
    tuple,     // `(A, B)`; `()` is the unit type
    fn,        // `fn(A, mut B) -> R ! E` and `unsafe fn(A)`
    pointer,   // `*T` and `*const T`, for `unsafe` code
    dyn,       // `dyn Shape`
    self,      // `Self`
    length,    // `8` in `Grid<8>` or `zeros<i32, 8>()`, a length parameter's argument (CLX-324)
};

struct TypeExpr {
    TypeExprKind kind;
    Span span;
    Path path;                    // named
    Slice<TypeExpr*> args;        // named: generic arguments; tuple: elements; fn: parameters
    Slice<ParamMode> modes;       // fn: each parameter's mode
    TypeExpr* inner = nullptr;    // optional, array, pointer: the element; fn: the result; dyn: the interface
    TypeExpr* error = nullptr;    // fn: the error type after `!`
    Expr* length = nullptr;       // array, length
    bool is_const = false;        // pointer
    bool is_unsafe = false;       // fn: `unsafe fn`, which only `unsafe` code can call
    bool callable = false;        // fn: `Fn(A) -> R`, a bound any closure or function it fits has (CLX-98)
    bool callable_mut = false;    // fn: `FnMut(A) -> R`, whose closures can change what they capture (CLX-161)
    bool c_abi = false;           // fn: `extern "C" fn(A) -> R`, a C function's address (CLX-333)
    // Filled in by the checker: whether it names a type alias, or holds a part that does, and
    // the type it was last resolved to, so an error about a value of that type can say it as
    // written, `Pt`, beside what it is, `(f64, f64)` (CLX-436).
    bool via_alias = false;
    Type* written = nullptr;
};

// ---------------------------------------------------------------------------------------------
// Expressions.

enum class ExprKind : std::uint8_t {
    int_lit, float_lit, bool_lit, char_lit, string_lit, none_lit,
    name,         // `x`, `Point`, `std.math.sin`: a path the checker resolves
    self,         // `self`
    unary,        // `-x`, `~x`, `not x`
    binary,       // `a + b` and every other infix operator, including `and`, `or` and `??`
    range,        // `a..b`, `a..=b`
    call,         // `f(a, name: b)`, and `f(a) |x| { ... }` with a trailing closure
    field,        // `a.b`, `a.0`
    optional_field,  // `a?.b`
    index,        // `a[i]`
    slice,        // `s[a..b]`, and the other ranges: `rhs` is the range
    unwrap,       // `a!`
    try_,         // `try f()`
    struct_lit,   // `Point { x: 1, y: 2 }`, `Point()` is a call
    array_lit,    // `[a, b, c]`, `[x; n]`
    tuple,        // `(a, b)`; `()` is the unit value
    block,        // `{ ... }` used as a value
    if_,          // `if c { } else { }`, `if let x = opt { }`
    match,        // `match v { p => e, ... }`
    closure,      // `|a, b| expr`
    loop,         // `loop { }`, which can `break` with a value
    unsafe_block, // `unsafe { }`
};

enum class Op : std::uint8_t {
    // unary
    neg, bit_not, log_not,
    // binary, by precedence from high to low
    mul, div, rem, add, sub, shl, shr, ushr, bit_and, bit_xor, bit_or, coalesce,
    eq, ne, lt, le, gt, ge, log_and, log_or,
};

const char* op_text(Op op);

struct Arg {
    Name name;  // for `f(name: value)`
    Expr* value = nullptr;
    bool is_mut = false;  // `f(mut x)`: passing a mutable view
    Span span;
};

struct FieldInit {
    Name name;
    Expr* value = nullptr;  // null for the shorthand `Point { x, y }`
    Span span;
};

struct MatchArm {
    Pattern* pattern = nullptr;
    Expr* guard = nullptr;  // `p if cond => e`
    Expr* body = nullptr;
    Span span;
    // Filled in by the ownership pass.
    bool consumes = false;      // the arm takes the value apart: its names own their parts
    Slice<Local*> drops;        // the names it owns that are dropped when it ends
};

struct Param;

// A local variable or parameter, made by the checker.
struct Local {
    Name name;
    Type* type = nullptr;
    Span span;
    bool is_var = false;     // `var`, which can be assigned again
    bool is_param = false;
    bool is_loop_var = false;  // a `for` loop's variable, which the loop assigns
    // A `for` loop's range whose ends are untyped literals, so its variable is an `i32`, which an
    // index or a `usize` parameter won't take: said once, at the range (CLX-289).
    Expr* literal_range = nullptr;
    bool range_hinted = false;
    bool is_part_view = false;  // a name `match mut` or `if let ... = mut` binds: a `mut` view of a part (CLX-233)
    ParamMode mode{};        // parameters: read, mut or own
    bool is_view = false;    // a parameter passed as a pointer: structs and arrays in read or mut mode
    // What the body did with it, for the unused and never-changed checks (D63).
    bool used = false;
    bool reassigned = false;
    bool mutated = false;
    bool captured = false;
    // Filled in by the ownership pass (D76).
    bool owns = false;           // it owns its value, so it's dropped when its scope ends
    bool clear_on_move = false;  // it might be moved where it's dropped, so a move zeroes it
    bool addressed = false;      // unsafe code has a pointer to it that it can be changed through
    bool shows_room = false;     // something asks how much room it has, so it has no `kept_in`
    // A `let` of a `split` that stops after its first few parts (CLX-309), at most 16: that split,
    // which puts the list's elements in a buffer on the stack declared with it, so dropping it
    // drops only the parts, and nothing where they're views (CLX-314). Or the list literal a `let`
    // that's never moved holds, whose elements are on the stack too (see `Expr::stays`).
    const Expr* stack_parts = nullptr;
    // A `var` that starts empty on each pass of a loop: the hidden list or `String` that holds its
    // memory from one pass to the next.
    Local* kept_in = nullptr;
};

// What the checker found a name or call to be.
enum class Ref : std::uint8_t { none, local, fn, const_, type, builtin, variant };

enum class Builtin : std::uint8_t { none, print, println, eprint, eprintln, panic, assert_, caller, embed, addr_of, null_ptr };

enum class CallKind : std::uint8_t {
    none,
    fn,          // a function, or a static function in an impl: `T.make()`
    method,      // `value.method()`: `lhs` of the callee is the receiver
    convert,     // `i64(x)`, `i8.wrap(x)`, `i32.saturate(f)`, `f32.nearest(d)`, `i64.round(d)`
    builtin,     // `println(...)` and the others in Builtin
    construct,   // `Point()`: a struct with every field at its default
    prim_method, // `x.abs()` and the other methods on primitive types
    variant,     // `Shape.Circle(r)`: an enum variant with data; `field_index` is the variant
    some,        // `some(x)`
    try_from,    // `i8.try_from(x)`, `Flag.try_from(n)`: a checked conversion to an optional
    builtin_method,  // a method of `String`, `str`, `List` or a pointer, or `x.copy()`: `bmethod` says which
    prim_static, // `i32.parse(s)`, `f64.from_bits(b)`, `String.from_utf8(bytes)`: `prim` says which
    value,       // `f(x)` where `f` is a function value (D122), `callee` of type `fn(...)`
    context,     // `f().context(text)`: `f`'s error as an `Error`, with `text`; `item` makes it (CLX-95)
    // `d.method()` on a `dyn I`, through its table (CLX-72): `lhs` of the callee is the receiver,
    // `item` the interface's function, and `field_index` its place in the table, whose functions'
    // types are the `dyn` type's `elems`.
    dyn,
};

enum class BMethod : std::uint16_t {
    none, copy, len, is_empty, push, pop, clear, insert, remove, swap_remove, swap, reserve, capacity, contains,
    truncate, push_str, starts_with, ends_with, byte_at, as_ptr, as_mut_ptr, set_len, get, cmp, sort,
    extend,  // on a `List`: a copy of each element of a list or an array, added at the end
    hash_add,  // `h.add(x)` on a `Hasher`
    java_hash,  // Java's `hashCode`, on anything with `JavaHash` and on floats (D105)
    utf16_len,  // on text, as Java's `length()`
    compute_if_absent,  // on a `JavaHashMap`, as Java's `computeIfAbsent` adds a key
    // On a `JavaHashMap` or a `JavaHashSet`: loops in the order the keys went in from now on, Java's
    // order again, and which it has.
    keep_order, forget_order, keeps_order,
    trim,  // on an `OpenHashMap` or an `OpenHashSet`, as fastutil's `trim()`
    // On a `LinkedMap` or a `LinkedSet`, at the ends of the order its keys are in (D109).
    first, last, pop_first, pop_last, move_to_first, move_to_last, insert_first, insert_last,
    push_first, push_last,  // on a `Deque`, which has `first`, `last`, `pop_first` and `pop_last` too
    take, replace,  // on an optional: its value moved out, leaving `none` or another value
    // On a `SortedMap` or a `SortedSet`, which has the ends too: the nearest key on a side, and
    // the keys in a range, only as what a `for` loop goes over (D112).
    floor, ceiling, lower, higher, range,
    // On a `PriorityQueue`, which has `push`, `pop`, `contains` and `remove` too: the least
    // element, and taking out the elements a list of marks picks, as Java's iterator does (D113).
    peek, remove_marked,
    runes, chars,  // on text, only as what a `for` loop goes over
    // On text: Java's `toLowerCase(Locale.ROOT)` and `toUpperCase(Locale.ROOT)`, and where some
    // text is first or last found in it (D117).
    to_lower_root, to_upper_root, find, find_last, to_bytes,
    // On text: a `String` sharing one copy of it that's never freed, as a literal's (CLX-202).
    interned,
    // On text: a part without whitespace or a prefix or suffix, which is copied only where it's
    // kept, as a slice is; and new text or lists of it. `join` is on a list of text.
    text_trim, text_trim_start, text_trim_end, trim_prefix, trim_suffix, split, split_once, split_whitespace, lines, text_replace,
    repeat, pad_start, pad_end, join,
    ptr_read, ptr_write, ptr_add, ptr_is_null, ptr_addr, ptr_cast, ptr_to_fn, ptr_to_box,  // on a pointer
    ptr_read_at, ptr_write_at, ptr_copy_from, ptr_copy_overlapping, ptr_zero,  // bulk/indexed pointer ops
    ptr_atomic_load_relaxed, ptr_atomic_load_acquire,
    ptr_atomic_store_relaxed, ptr_atomic_store_release,
    ptr_atomic_cas_acq_rel, ptr_atomic_fetch_add_relaxed, ptr_atomic_fetch_add_acq_rel,
    // The rest of C's atomic operations that a lock-free structure needs. `cas_seen` gives the
    // value it found, which is the one expected when it stored.
    ptr_atomic_load_seq_cst, ptr_atomic_store_seq_cst, ptr_atomic_exchange_acq_rel, ptr_atomic_cas_seen_acq_rel,
    ptr_atomic_fetch_sub_relaxed, ptr_atomic_fetch_sub_acq_rel, ptr_atomic_fetch_or_acq_rel, ptr_atomic_fetch_and_acq_rel,
    addr_to_ptr, addr_to_fn,  // on a `usize`: the pointer, or the C function, at that address (CLX-389)
    box_into_ptr,  // `b.into_ptr()` on a `Box` (CLX-333)
    // On an `Arena`: a list from it, freeing everything at once, and the bytes taken since; and
    // on an `ArenaList`, a `List` with its elements (D114).
    arena_list, arena_reset, arena_used, to_list,
    // On a queue's ends: sending, taking a message that's there or waiting for one, another
    // end, and closing one; and starting and joining a thread (D121).
    queue_send, queue_next, queue_wait, queue_wait_for, queue_sender, queue_share, queue_close, thread_spawn, thread_join,
    lib_open, lib_find, lib_has, lib_close,
    // On a `List`, calling a closure or a function on its elements; and `map` on an optional
    // (CLX-98).
    list_map, list_filter, list_retain, list_any, list_all, list_count, list_find, list_position, sort_by, sort_by_key,
    opt_map,
    reverse,  // a list's or an array's elements, in place, the last first
    // On a list or an array: its numbers added up, and its least and greatest element.
    list_sum, list_min, list_max,
    // On a `SlotMap`, which has `insert`, `remove`, `get` and the rest too: a list of the handles
    // of its values; and on a `Handle`, its slot's index and generation (CLX-69).
    handles, handle_index, handle_generation,
    values,  // on a map, only as what a `for` loop goes over: its values, which `in mut` changes (CLX-71)
    // SIMD vector static constructors and methods (CLX-710).
    simd_splat, simd_zero, simd_new, simd_from_halves, simd_load, simd_load_array, simd_from_bits,
    simd_shuffle, simd_load_u8, simd_from_u64_bytes, simd_from_u32_bytes,
    simd_store, simd_to_array, simd_lo, simd_hi, simd_with,
    simd_abs, simd_sqrt, simd_floor, simd_ceil, simd_rint, simd_mul_add,
    simd_min, simd_max, simd_fast_min, simd_fast_max, simd_clamp,
    simd_eq, simd_ne, simd_lt, simd_le, simd_gt, simd_ge,
    simd_select, simd_movemask, simd_any, simd_all,
    simd_permute, simd_madd, simd_reduce_add, simd_reduce_min, simd_reduce_max,
    simd_to_bits, simd_bitcast,
    simd_to_f32x4, simd_to_f64x4, simd_to_f32x8, simd_to_f64x2, simd_trunc_i32x4, simd_trunc_i32x8,
};

enum class Conv : std::uint8_t { none, exact, wrap, saturate, nearest, round };

enum class PrimMethod : std::uint8_t {
    none, abs, min, max, is_nan, sqrt, floor, ceil, wrapping_add, wrapping_sub, wrapping_mul, floor_div, floor_mod,
    checked_add, checked_sub, checked_mul, checked_div, checked_rem, saturating_add, saturating_sub, saturating_mul,
    to_bits, rotate_left, rotate_right, total_cmp, mul_add, rint, trailing_zeros, leading_zeros, count_ones,
    widening_mul,  // on an unsigned integer: the whole product, as its low and high halves (CLX-102)
    is_finite, is_infinite,  // on a float (CLX-283)
    parse, from_bits, from_utf8,  // prim_static
    div_wide,  // prim_static: a number twice as wide as the type, divided by one of it (CLX-102)
    parse_radix,  // prim_static: an integer in text in a base from 2 to 36, as Java's `parseInt(s, radix)`
};

// What `Expr::literal` is for any other expression.
inline const Token no_token;

// What few expressions have: most are names, literals, calls and fields, which need none of it.
struct ExprParts {
    std::uint32_t tuple_index = 0;  // field: the element, as written
    std::uint32_t loop_id = 0;   // loop, match: its labels in C, filled in by the checker
    // split: when a `let` keeps the list and its only uses are indexes by literals to look at a
    // part, how many parts those reach, where the split stops; 0 for all of them (CLX-309).
    std::uint32_t split_first = 0;
    Slice<Expr*> interpolations;  // string_lit: the parsed `{expr}` parts, in order
    Slice<TypeExpr*> type_args;  // name, struct_lit: generic arguments, `f<i32>(x)`, `Pair<i32, str> { ... }`
    Expr* trailing = nullptr;  // call: a trailing closure
    Path type_path;          // struct_lit
    Slice<FieldInit> fields; // struct_lit
    Slice<Expr*> elems;      // array_lit, tuple; struct_lit: the field values in declaration order
    Expr* repeat = nullptr;  // array_lit `[x; n]`: the count
    Pattern* let_pattern = nullptr;  // if_: `if let p = e`
    Expr* else_ = nullptr;       // if_: a block expression or another if_
    Expr* scrutinee = nullptr;   // match
    Slice<MatchArm> arms;        // match
    Slice<Param> params;         // closure
    Expr* body = nullptr;        // closure
    // Filled in by the checker.
    // A value that becomes a `dyn I` where it's used: the `dyn` type, and for each of the methods
    // in its table, the function its own type has (CLX-72). It keeps its own type, as `type`.
    Type* to_dyn = nullptr;
    Slice<Item*> dyn_fns;
    // call: written `Iface.method(x, ...)` and rewritten as `x.method(...)` that looks only in
    // that interface. A copy for an instance keeps the rewrite.
    Item* only_interface = nullptr;
    // Filled in by the ownership pass (D76), as `split_first` is.
    // A `var` String that may hold a view (CLX-310). On a part of text given to it, the var itself:
    // the part is a view where the var holds one, and a copy where it owns its bytes. On the var's
    // name where it moves: a view becomes a string of its own. `view_parts` on `x.copy()` given
    // to it makes the copy a view of `x`.
    const Local* part_of_var = nullptr;
    Local* hidden = nullptr;     // match, if let: the new value matched, held for the arms
    Slice<Local*> let_drops;     // if let: what the first branch drops when it ends
    Slice<Local*> exit_drops;    // try_: what's dropped when it passes the error up
};

inline const ExprParts no_parts;

struct Expr {
    // The largest programs have millions of these, so the small fields are together: a pointer after
    // each flag would leave seven bytes unused.
    ExprKind kind;
    bool parens = false;  // written in parentheses, which the precedence rules (D63) look at
    bool bool_value = false;
    bool is_tuple_index = false;
    bool box_value = false;  // index: `b.value` of a `Box`, which the checker makes an index of its one element
    bool map_find = false;   // index: `m.find(k)`, which the checker makes an index that may find nothing (CLX-228)
    Op op{};
    bool inclusive = false;  // range
    // Filled in by the checker.
    Ref ref = Ref::none;
    CallKind call = CallKind::none;
    Builtin builtin = Builtin::none;
    Conv conv = Conv::none;
    PrimMethod prim = PrimMethod::none;
    // A compile-time constant. When `has_bits`, its value is in `const_bits`: integers, chars and
    // runes as two's complement (sign-extended for signed types), bools as 0 or 1, and floats as
    // the bits of the f64 holding the value.
    bool is_const = false;
    bool has_bits = false;
    bool is_nan_const = false;   // `f64.NAN`, which comparing with is an error
    bool let_unwraps = false;    // if_: `if let p = opt` matches `p` against the optional's value
    bool from_while = false;     // loop, if_: what a `while let` is parsed as (D111)
    bool by_mut = false;         // match, if_: `match mut place` and `if let p = mut place`, whose
                                 // names are `mut` views of the place's parts (CLX-233)
    bool print_into = false;     // `s.push_str("..{x}..")`: the parts print straight into `s`,
                                 // which none of them mentions, with no string between
    bool str_view = false;       // a `str` passed for a `String` that's only looked at: it goes as
                                 // a `String` viewing the same bytes (CLX-141)
    bool sized_index = false;    // index, slice: in a generic function, of an array whose length is a
                                 // length parameter, so an instance checks a constant index when it
                                 // runs, as code that runs only for some lengths can hold one (CLX-323)
    // call: `a + b` or `-a` on a struct, an enum or a type parameter, which the checker made a
    // call of the operator interface's function. `op` is still the operator (CLX-143).
    bool from_operator = false;
    // call: `a[k]` or `a[k] = v` on a type of one's own, which the checker made a call of
    // `Index.index` or `SetIndex.set_index` (CLX-72). A copy for an instance stays a call.
    bool from_index = false;
    // if_: `a?.m(args)`, which the checker made `if let v = a { v.m(args) } else { none }` and
    // wraps the call in `some` once it knows the call's type, unless it's an optional already or
    // `()` (CLX-282). A copy for an instance stays an `if`.
    bool optional_call = false;
    BMethod bmethod = BMethod::none;
    // Filled in by the ownership pass (D76).
    bool moves = false;          // name: this use moves the local's value away
    bool temp = false;           // a new value that isn't `Copy`, only looked at: it's kept in a
                                 // temporary that's dropped at the end of the statement
    bool stays = false;          // a list literal that's only looked at where it's made, so its
                                 // elements can be on the stack
    bool part_move = false;      // field: moved out of a new value, whose other parts are dropped
    bool changes = false;        // a place: this use can change what's in it (CLX-572)
    // A part of text, or `split`, `lines`, `split_whitespace` or `split_once`, whose parts a `let`
    // or `if let` keeps: they're views of the text, not copies, since nothing moves them and the
    // text stays as it is while they're in scope (CLX-293).
    bool view_parts = false;
    bool own_view = false;
    bool drop_hidden = false;    // match, if let: `hidden` is dropped when it ends
    bool let_consumes = false;   // if let: the first branch takes the value apart

    Span span;
    Name member;        // field, optional_field: the field name (empty for a tuple index)
    // Filled in by the checker.
    std::uint32_t field_index = 0;  // field: the field, or the tuple element; a variant: its index

    // `no_parts` until `add` gives the expression its own.
    const ExprParts* parts = &no_parts;
    const Token* literal = &no_token;  // int, float, char and string literals keep their token
    Path path;          // name
    Expr* lhs = nullptr;  // binary, range, index (the base), field (the base), unwrap, try_, unary
    Expr* rhs = nullptr;  // binary, range (null for an open end), index (the index)
    Expr* callee = nullptr;  // call
    Slice<Arg> args;         // call
    Block* block = nullptr;      // block, loop, unsafe_block; if_: the then-branch
    Expr* cond = nullptr;        // if_: the condition, or the optional for `if let`
    // Filled in by the checker.
    Type* type = nullptr;
    Local* local = nullptr;      // a name that's a local
    Item* item = nullptr;        // a name that's a function or constant; the function a call calls
    Type* named_type = nullptr;  // a name or path that's a type, such as `i32` or `Point`
    Slice<Expr*> ordered_args;   // call: the arguments in parameter order, after names are matched
    std::uint64_t const_bits = 0;

    Expr() = default;
    // A copy has parts of its own, so that changing one leaves the other as it is.
    Expr(const Expr& e, Arena& arena) : Expr(e) {
        if (parts != &no_parts) parts = arena.make<ExprParts>(*parts);
    }
    Expr& operator=(const Expr&) = delete;

    // The parts, to change.
    ExprParts& add(Arena& arena) {
        if (parts == &no_parts) parts = arena.make<ExprParts>();
        return const_cast<ExprParts&>(*parts);
    }

private:
    Expr(const Expr&) = default;
};

// ---------------------------------------------------------------------------------------------
// Patterns.

enum class PatternKind : std::uint8_t {
    wildcard,  // `_`
    binding,   // `x`, `mut x`
    literal,   // `1`, `"a"`, `'c'`, `true`, `-1`
    range,     // `1..5`, `'a'..='z'`
    variant,   // `Shape.Circle(r)`, `Circle(r)`, `some(x)`, `ok(v)`, `err(e)`, `Flag.OnGround`
    record,    // `Rect { w, h: height }`
    tuple,     // `(a, b)`
    none,      // `none`
    or_,       // `A | B`: any of the alternatives in `elems`
};

struct FieldPattern {
    Name name;
    Pattern* pattern = nullptr;  // null for the shorthand `{ w }`, until the checker makes it a binding
    Span span;
    std::uint32_t index = 0;     // filled in by the checker: the field's position
};

struct Pattern {
    PatternKind kind;
    Span span;
    Name name;           // binding
    bool is_mut = false; // binding
    Path path;           // variant, record
    Slice<Pattern*> elems;      // variant payload, tuple
    Slice<FieldPattern> fields; // record
    bool has_rest = false;      // record `{ x, .. }`
    Expr* value = nullptr;      // literal, range start
    Expr* end = nullptr;        // range end
    bool inclusive = false;     // range

    // Filled in by the checker.
    Type* type = nullptr;       // the type of the value matched
    Local* local = nullptr;     // binding
    std::uint32_t variant = 0;  // variant: the enum variant's index; for an optional, 1 is `some`
};

// ---------------------------------------------------------------------------------------------
// Statements and blocks.

enum class StmtKind : std::uint8_t {
    let,       // `let x = e`, `var x: T = e`, `let (a, b) = t`, `let x = opt else return 0`
    assign,    // `a = b`, `a += b`
    expr,      // an expression on its own line
    return_,
    break_,
    continue_,
    fail,      // `fail e`
    while_,
    for_,      // `for x in e { }`, `parallel for x in mut xs { }`
    checkout,  // `checkout x = c[key] else continue`
    item,      // a nested `fn` or `const`
};

// A local a `parallel for` body uses from outside it, which the body's C function reaches
// through the loop's context.
struct Capture {
    Local* local = nullptr;
    bool written = false;  // the body changes elements of it, at the loop's own index
};

struct Stmt {
    // The small fields are together, as in `Expr`.
    StmtKind kind;
    bool is_var = false;           // let: `var`
    Op op{};                       // assign: the compound operator
    bool compound = false;         // assign
    bool is_parallel = false;      // for_
    bool iter_mut = false;         // for_: `in mut xs`
    bool by_mut = false;           // let-else: `let p = mut place else`, whose names are `mut` views
                                   // of the place's parts until the block ends (CLX-245)
    // Filled in by the checker.
    bool let_unwraps = false;      // let-else: the pattern matches the optional's value
    bool map_values = false;       // for: `m.values()`, with `value` now `m`, so the loop gives the values alone (CLX-71)
    // for: what's around what it goes over, with `value` now that (CLX-101).
    bool rev = false;              // `.rev()`: from the last to the first
    std::uint8_t enumerate = 0;    // `.enumerate()`: 1 counts the passes, 2 gives each element's index, as in `.enumerate().rev()`
    BMethod text_iter = BMethod::none;  // for: `s.runes()`, `s.chars()`, `s.split(sep)`, `s.lines()` or `s.split_whitespace()`, with `value` now `s`
    // Filled in by the ownership pass (D76).
    bool drop_old = false;         // assign: the target's old value is dropped first
    bool drop_value = false;       // let `_ = e`: the value is dropped at once
    bool consumes = false;         // let with a pattern: it takes the value apart
    bool drop_hidden = false;      // for: `hidden` is dropped after the loop

    Span span;
    // Filled in by the checker.
    std::uint32_t loop_id = 0;     // while, for: its labels in C

    Pattern* pattern = nullptr;    // let, for, checkout
    TypeExpr* type = nullptr;      // let
    Expr* value = nullptr;         // let, assign (the right side), expr, return_, break_, fail, for_ (the iterable)
    Expr* target = nullptr;        // assign
    Expr* else_ = nullptr;         // let-else and checkout-else: the diverging expression or block
    Block* else_block = nullptr;
    Expr* cond = nullptr;          // while_
    Block* body = nullptr;         // while_, for_
    Expr* pool = nullptr;          // for_: `parallel(pool) for`
    Item* item = nullptr;
    // Filled in by the checker.
    Local* local = nullptr;        // let, for: the variable bound by a plain name
    Item* convert = nullptr;       // fail: what makes the value an `Error`, in a function that fails with one (CLX-95)
    Type* elem_type = nullptr;     // for: the element type
    Expr* text_sep = nullptr;      // for: the `sep` of `s.split(sep)`
    Expr* range_of = nullptr;      // for: the range of `m.range(a..b)`, with `value` now `m` (D112)
    Expr* zip_with = nullptr;      // `a.zip(b)`: `b`
    Expr* step = nullptr;          // `(a..b).step_by(n)`: `n`
    Type* item_type = nullptr;     // with `enumerate`: what each count is paired with
    Expr* iter_next = nullptr;     // over an `Iterator`: the call of `next`, on `value` or on `hidden`
    // for: what it goes over as written, before the checker took adaptors and methods such as
    // `m.range(a..b)` off it, so a generic instance's copy checks that again with its own types.
    Expr* written = nullptr;
    Slice<Capture> captures;       // parallel for: the outer locals its body uses, in order of first use
    // Filled in by the ownership pass (D76).
    Slice<Local*> drops;           // return, break, continue: what's dropped before leaving
    Local* hidden = nullptr;       // let with a pattern, for: the new value matched or iterated
    Slice<Local*> pass_drops;      // for over an `Iterator`: what each pass drops at its end
    Slice<Local*> keeps;           // while, for: what holds memory from one pass to the next (`Local::kept_in`)
};

struct Block {
    Span span;
    Slice<Stmt*> stmts;
    // The last expression, if the block ends with one: the block's value.
    Expr* tail = nullptr;
    Slice<Local*> drops;  // filled in by the ownership pass: what's dropped at its end
    Slice<Local*> keeps;  // of a `loop`: as `Stmt::keeps`
};

// ---------------------------------------------------------------------------------------------
// Items.

struct Param {
    Name name;
    ParamMode mode = ParamMode::read;
    TypeExpr* type = nullptr;  // null for a bare `self`, or a closure parameter without a type
    Expr* default_value = nullptr;
    bool is_self = false;
    Span span;
    Local* local = nullptr;  // filled in by the checker
};

struct Attribute {
    Path name;
    Slice<Arg> args;
    Span span;
    bool from_library = false;  // an imported attribute overrides the compiler's meaning
};

struct GenericParam {
    Name name;
    Slice<TypeExpr*> bounds;  // `T: Shape + Hash`
    Span span;
    // `const N: usize`, a length parameter, which stands for an array's length (CLX-323), and
    // the type written after it.
    bool is_const = false;
    TypeExpr* const_type = nullptr;
};

enum class ItemKind : std::uint8_t {
    fn, struct_, enum_, interface, impl, const_, import, extern_block, attribute_block, type_alias,
};

struct FieldDecl {
    Name name;
    TypeExpr* type = nullptr;
    Expr* default_value = nullptr;
    bool is_pub = false;
    Slice<Attribute> attributes;
    std::string_view doc;
    Span span;
    Type* resolved = nullptr;  // filled in by the checker
};

struct VariantDecl {
    Name name;
    Slice<TypeExpr*> payload;   // `Circle(f64)`
    Slice<FieldDecl> fields;    // `Rect { w: f64, h: f64 }`
    bool has_fields = false;
    Expr* value = nullptr;      // `OnGround = 1`
    std::string_view doc;
    Span span;
    // Filled in by the checker.
    Slice<Type*> types;         // the data's types: the payload's, or the fields' in order
    std::uint64_t tag = 0;      // the value of its tag
};

struct ImportName {
    Name name;
    Name alias;  // `Name as Alias`; no name when it isn't renamed
    Span span;
    Span alias_span;
};

struct Item {
    ItemKind kind;
    Span span;
    Span name_span;
    Name name;
    bool is_pub = false;
    std::string_view doc;  // the `///` lines before it, joined with newlines
    Slice<Attribute> attributes;
    Slice<GenericParam> generics;
    // fn
    Slice<Param> params;
    TypeExpr* result = nullptr;
    TypeExpr* error = nullptr;   // after `!`
    Block* body = nullptr;       // null for a declaration without a body (interfaces, extern)
    bool is_extern = false;      // `extern "C" fn`
    bool is_unsafe = false;      // `unsafe fn`: calling it needs `unsafe`
    bool track_caller = false;   // `@track_caller`: its panics name the place that called it
    std::uint8_t inline_hint = 0; // 1 = `@inline`, 2 = `@noinline`, 3 = `@cold` (CLX-725)
    bool exported = false;       // `@export`: a library exports it under its own name (D123)
    bool generated = false;      // an attribute generated it (D124), so "never used" isn't the program's mistake
    // `Generated.require_use` asked for it (CLX-713): what to say, at the attribute's use, when
    // nothing outside the code generated with it names it.
    std::string_view require_message;
    Span require_at;
    bool named_outside = false;  // filled in by the checker
    bool is_attribute = false;   // `@attribute`: a function the compiler runs while compiling (D57, D124)
    bool is_handle = false;      // `@handle`: a struct that stands for something of the system's, which can't be copied
    // `@repr(c)` or `@repr(c, "name")`: a struct laid out as C lays out one with its fields, in
    // their order, so C can be given a pointer to it, by this name in a library's header. An enum's
    // numbers are in the header, as constants named for this and the variant.
    bool repr_c = false;
    // `@repr(c_union)`: its fields share their bytes, as a C union's do, so it holds one at a time.
    // It has `repr_c` too.
    bool c_union = false;
    std::string_view repr_name;
    // `@deterministic` and `@effects(...)`: which effects it may have, in the bits of effects.h, and
    // where that's said. On a C function, which nothing can look into, the ones it has.
    std::uint16_t effects = 0;
    bool effects_said = false;
    Span effects_at;
    // `@no_alloc`, `@realtime` and the others of contracts.h, as its bits, and where the first is. On a C
    // function, what `@assume(...)` says of it, and why.
    std::uint16_t contracts = 0;
    Span contracts_at;
    std::uint16_t assumes = 0;
    std::string_view assume_reason;
    bool is_test = false;        // `@test`: a test, which `calx test` runs in a process of its own (CLX-87)
    bool on_load = false;        // `@on_load`: a C-ABI library runs it as the system loads the library (CLX-736)
    // std.panic's `isolate` (1), `isolate_owned` (2) or `isolate_unsafe` (3), std.plugin's `enter`
    // (4), `enter_mut` (5), `enter_copy` (6), `enter_read` (7) or `enter_slots` (8), or std.memory's
    // `Global.put` (9) or `Global.take` (10), whose bodies the emitter writes: the function runs
    // under a catch (CLX-535), as a plugin's call, in its heap (CLX-74), or moves a value in or out
    // of its type's cell (CLX-738).
    std::uint8_t isolate = 0;
    // std.plugin's `Heap.run`, `Slots.start/run` and `Instance.start/call/read`: a closure
    // given to one is checked as one given to a plugin's call, and the types a call gives it are
    // checked for what a plugin can keep or give back (CLX-74).
    bool plugin_entry = false;
    // `@export_c` or `@export_c("name")`: a function C calls, by `export_name`, with the C ABI,
    // as a library's entry point or a callback (CLX-333, CLX-334).
    bool export_c = false;
    std::string_view export_name;
    // `@export_c(on_panic: -1)`: what it gives C back when the static library panics inside it, a
    // constant of its result type, rather than the result type's zero (CLX-407).
    Expr* export_on_panic = nullptr;
    bool export_host = false;  // executable callback into the program's heap
    // `@import_module("calcite_v1")` or `@import_module("calcite_v1", "log")` on an `extern "C"`
    // block or C function: the WebAssembly import module (and optional import name) when targeting
    // `wasm32`; ignored on native targets so the same source builds both ways (CLX-7).
    std::string_view import_module;
    std::string_view import_name;
    // `@link_name("memmove")` on a C function: the C function it calls, under its own name and
    // with its own types, which needn't match another declaration's (CLX-737). Its C declaration
    // is `link_c_name`, and `c_name` is a `const volatile` pointer to it that calls go through.
    std::string_view link_name;
    std::string_view link_c_name;
    // A `@handle` struct's `fn drop(mut self)`, which runs when a value of it is dropped (CLX-332).
    Item* drop_fn = nullptr;
    // A struct with `unsafe impl Send for S {}`: it's `Send` though its fields hold pointers, since
    // the code says what they point at can be used from another thread (CLX-333).
    bool send_vouched = false;
    // A closure's body, as a function of its own (CLX-98), which each C file that reaches it
    // copies, as instances are. It reads `captures`, the locals of the code around it that it
    // names, through their addresses; one that captures nothing and is a `fn(...)` value takes
    // no addresses at all (`plain`). Passed to an `FnMut` bound, it can change some of them
    // (`changes`, CLX-161).
    bool is_closure = false;
    bool plain = false;
    bool uses_unsafe = false;
    bool plugin_checked = false;
    Slice<Local*> captures;
    Slice<Local*> changes;
    Slice<Expr*> capture_writes;  // places in those locals that the closure changes, including in nested closures
    Item* closure_in = nullptr;  // the function or closure it's written in, null outside one
    std::string_view abi;
    // struct, enum
    Slice<FieldDecl> fields;
    bool is_tuple_struct = false;  // `struct Name(String)`
    Slice<VariantDecl> variants;
    TypeExpr* repr = nullptr;    // `enum Flag: u8`
    // interface and impl
    TypeExpr* interface = nullptr;  // impl: `impl Shape for Square`
    TypeExpr* self_type = nullptr;  // impl: the type; type_alias: the aliased type
    Slice<Item*> members;           // interface, impl, extern_block, attribute_block
    Slice<TypeExpr*> type_bounds;   // type_alias in an interface: `type Item: Display + Hash`
    // const
    TypeExpr* type = nullptr;
    Expr* value = nullptr;
    // A constant whose value is `embed("file")` (CLX-238): the file's full path, with `/`s, and
    // its size and modified time when it was checked, which its C carries so that its object is
    // made again when the file changes.
    std::string_view embed_file;
    std::uint64_t embed_size = 0;
    std::int64_t embed_time = 0;
    // import
    Path import_path;
    Slice<ImportName> import_names;  // `import a.b.{X, Y}`; empty for `import a.b`, the module itself
    Name import_alias;               // `import a.b as c`; no name when it isn't renamed
    Span import_alias_span;
    Module* imported = nullptr;      // filled in by the loader: the module it names

    // Filled in by the checker.
    Module* module = nullptr;     // the module it's written in
    Type* declared = nullptr;     // struct: its type; const: the constant's type
    Type* result_type = nullptr;  // fn
    Type* impl_type = nullptr;    // a function in an impl block: the type
    bool is_method = false;       // its first parameter is the impl's type
    bool used = false;            // referred to from somewhere other than itself
    bool checked_signature = false;
    std::string_view c_name;
    // Generics.
    Slice<Type*> type_params;     // what it's generic over: an impl's parameters, then its own; an interface member's `Self` first
    Item* origin = nullptr;       // an instance: the generic item it was made from
    Slice<Type*> type_args;       // an instance: what each of `type_params` stands for
    Item* interface_item = nullptr;  // impl of an interface, and a member of either: the interface
    Span instance_site;           // an instance: where it was first needed, for notes on its errors
    std::uint32_t instance_depth = 0;
    bool resolved = false;        // struct, enum: its fields have types
    bool resolving = false;
    bool body_skipped = false;    // incremental Tier 2: body not parsed/checked/emitted
};

struct Module {
    std::uint32_t file = 0;
    Path name;  // from `module a.b.c`, or else filled in by the loader from the file's place
    std::string_view doc;
    Slice<Item*> items;
    std::string_view prefix;  // filled in by the checker: its items' C names start with this
    bool builtin = false;     // `std.core`, which the compiler holds, not a file (D102)
    bool is_stub = false;     // incremental: loaded from cached stripped interface stub
    bool has_target = false;  // some functions may be absent from the checked tree
    bool untrusted = false;   // `--sealed`: from a package the command doesn't name with `--trust-package`
};

// Calls `fe` on each expression directly inside `e`, and `fb` on each block.
template <class FE, class FB>
void each_child(Expr* e, FE&& fe, FB&& fb) {
    for (Expr* x : {e->lhs, e->rhs, e->callee, e->parts->repeat, e->cond, e->parts->else_, e->parts->scrutinee, e->parts->body, e->parts->trailing}) {
        if (x) fe(x);
    }
    for (Arg& a : e->args) fe(a.value);
    for (Expr* x : e->parts->elems) if (x) fe(x);
    for (FieldInit& f : e->parts->fields) if (f.value) fe(f.value);
    for (Expr* x : e->parts->interpolations) fe(x);
    if (e->block) fb(e->block);
    for (MatchArm& a : e->parts->arms) {
        if (a.guard) fe(a.guard);
        if (a.body) fe(a.body);
    }
}

// Calls `fe` on each expression directly inside the block's statements and tail, and `fb` on
// each block they hold.
template <class FE, class FB>
void each_child(Block* b, FE&& fe, FB&& fb) {
    for (Stmt* s : b->stmts) {
        for (Expr* x : {s->value, s->target, s->else_, s->cond, s->pool, s->step, s->zip_with, s->range_of, s->text_sep}) {
            if (x) fe(x);
        }
        if (s->else_block) fb(s->else_block);
        if (s->body) fb(s->body);
    }
    if (b->tail) fe(b->tail);
}

}  // namespace calx
