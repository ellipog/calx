// Checked types. Every type is interned, so two types are the same exactly when their pointers are.
#pragma once

#include <cstdint>
#include <mutex>
#include <string>
#include <tuple>
#include <unordered_map>
#include <vector>

#include "common.h"

namespace calx {

struct Item;

enum class TypeKind : std::uint8_t {
    error,     // after an error, so one mistake isn't reported again everywhere it flows
    unit,      // `()`, what a function with no `->` returns
    never,     // what `panic(...)` and a `loop` without `break` give: it fits any type
    bool_,
    int_,      // i8 to u64, and usize
    char_,     // a UTF-16 code unit, Java's `char`
    rune,      // a Unicode scalar value
    float_,    // f32, f64
    simd,      // fixed-width SIMD vectors (CLX-710): f32x4, f32x8, f64x2, f64x4, i32x4, i32x8, etc.
    str,       // a read-only view of UTF-8 bytes
    string,    // `String`: UTF-8 bytes it owns
    list,      // `List<T>`: a growable array that owns its elements
    deque,     // `Deque<T>`: a growable ring of elements, which it owns, taken from and added at both ends
    map,       // `Map<K, V>` or `JavaHashMap<K, V>`: a hash table of keys to values, which it owns
    set,       // `Set<T>` or `JavaHashSet<T>`: a hash table of values, which it owns
    struct_,
    array,     // `[T; N]`
    enum_,
    optional,  // `T?`
    tuple,     // `(A, B)`, with at least two elements
    param,     // a generic function's or type's parameter, such as `T` in `fn f<T: Shape>`
    pointer,   // `*T` and `*const T`, only in `unsafe` code and `extern` signatures
    arena,     // `Arena`: a bump allocator that frees everything at once (D114)
    // A queue between threads (D121): `Sender<T>` adds messages and `Receiver<T>` takes them, and
    // the queue lasts while either has an end of it. `Thread` is a thread `Thread.spawn` started.
    sender,
    receiver,
    thread,
    library,   // `Library`: a library the program opened while it runs (D123)
    // `fn(A, mut B) -> R`: a plain function as a value (D122). `elems` are its parameters' types
    // and `modes` their modes, and `elem` is what it gives back, a result when it can fail.
    fn_,
    // `|x| x + n`: a closure, each its own type (CLX-98). `item` is the function its body is, and
    // `call` what it's called as, a `fn_` type. It reads what it captures where it is, so it's
    // only ever an argument: it's never stored, returned, sent or copied by the program. In C it's
    // the addresses of what it captures, which its function reads.
    closure,
    // `dyn Shape`: a value of any type that implements the interface `item`, which it owns on the
    // heap, and whose methods it calls through a table of that type's functions (CLX-72). In C
    // it's the value's address and the table's.
    dyn,
    // `SlotMap<T>`: values it owns in slots, each reached by the `Handle<T>` its insert gave
    // back, which goes stale once the value is removed, since its slot's generation moves on
    // (CLX-69). In C it's a growable array of slots and the head of a list through the free ones.
    slot_map,
    // `Handle<T>`: a slot's index and generation in a `SlotMap<T>`. It's two numbers, so it's
    // copied, compared, hashed and sent as one.
    handle,
    // An array's length as a generic argument (CLX-323): what a length parameter, `const N:
    // usize`, stands for in an instance, as `length`. It's never a value's type.
    length,
};

// Which hash table a map or a set is: Calx's own, Java's `HashMap` (D105), fastutil's open hash
// table (D107), or Calx's own with a list through its keys in the order they went in (D109).
// Each goes in its own order.
enum class TableKind : std::uint8_t { native, java, fastutil, linked, sorted };

struct Type {
    TypeKind kind;
    std::uint8_t bits = 0;   // int_ and float_; usize says 64, and is_usize marks it
    bool is_signed = false;
    bool is_usize = false;
    Type* elem = nullptr;    // array, optional, list, set; map: the values
    Type* key = nullptr;     // map: the keys
    Type* entry = nullptr;   // map: `(K, V)`, what the table holds and a `for` loop goes over
    std::uint64_t length = 0;
    Slice<Type*> elems;      // tuple; fn_: the parameters; dyn: its table's functions, as `fn` types without the receiver
    Slice<std::uint8_t> modes; // fn_: each parameter's mode, a ParamMode; dyn: each function's receiver's
    bool unsafe_fn = false;  // fn_: `unsafe fn`, which only `unsafe` code can call
    // fn_: `extern "C" fn(A) -> R`, a C function's address, which takes and gives C types and is
    // called with the C ABI (CLX-333). It's an `unsafe fn` too.
    bool c_abi = false;
    Item* item = nullptr;    // struct_, enum_
    Type* repr = nullptr;    // enum_: the integer type of its tag
    bool has_data = false;   // enum_: some variant holds data, so it's a tagged union in C
    // Generics. A use of a generic struct or enum, such as `Pair<i32, str>`, is its own type, with
    // its own copy of the item whose field types have the arguments in place of the parameters.
    Item* generic = nullptr; // struct_, enum_: the generic item this is an instance of
    Slice<Type*> args;       // struct_, enum_: the instance's arguments
    Slice<Item*> bounds;     // param: the interfaces it must implement
    bool copy_bound = false; // param: it has the bound `Copy`
    bool equal_bound = false;   // param: it has the bound `Equal`, so `==` works on it
    bool display_bound = false; // param: it has the bound `Display`, so it can be shown in a string
    bool hash_bound = false;    // param: it has the bound `Hash`, so it can be a key, and `==` works on it
    bool order_bound = false;   // param: it has the bound `Order`, so `<` and `cmp` work on it, and `==`
    bool open = false;       // it mentions a parameter, so it's only checked, never emitted
    bool is_const = false;   // pointer: `*const T`, which can't be written through
    bool has_pointer = false; // it is or holds a pointer
    bool is_result = false;  // enum_: `T ! E`, what a call to a function that can fail gives back
    TableKind table = TableKind::native;  // map, set: which table it is
    // list: a `PriorityQueue<T>`, a binary heap in Java's order (D113). It's a list in memory, so
    // it's freed, copied, compared, shown and gone over as one, but it's its own type, and only
    // the heap's methods change it.
    bool heap = false;
    // list: a `Box<T>`, which owns one value on the heap, so a type can hold itself through it.
    // It's a list of that one value in memory, so it's freed, copied, compared and hashed as one,
    // but it's its own type: `b.value` is the value, and it has no list methods.
    bool boxed = false;
    // list, boxed: a `Shared<T>`, a box whose one value every copy shares, which nothing changes.
    // A count of its owners comes before the value in its memory; copying it counts one more,
    // and the last one dropped frees it.
    bool shared = false;
    bool java_hash_bound = false; // param: it has the bound `JavaHash`, so it has Java's `hashCode`
    bool send_bound = false;      // param: it has the bound `Send`, so it can go in a message (D115)
    // list: an `ArenaList<T>`, whose memory comes from an `Arena` (D114). It's a list in memory,
    // with the arena beside it, so it's gone over, indexed, compared and shown as one, but it
    // grows from its arena, frees nothing itself, and can't move or be stored.
    bool arena_list = false;
    bool scoped = false;     // it is or holds an `ArenaList`, so it's only ever a variable or parameter of its own
    // closure: what it's called as; param: its bound `Fn(A) -> R`, what what it stands for can be
    // called as. Either is a `fn_` type (CLX-98).
    Type* call = nullptr;
    // param: its bound is `FnMut(A) -> R`, so what it stands for can change what it captures and
    // is called one call at a time; closure: it changes what it captures (CLX-161).
    bool call_mut = false;
    // param: an associated type of a type that's still a parameter, as `C.Item` is for
    // `C: Container` (CLX-72): `assoc_base` is the type, `item` the interface, an instance for a
    // generic one, and `assoc` its `type` member. It has the bounds the interface gives it, and
    // stands for the type an impl gives once `assoc_base` is a real type.
    Type* assoc_base = nullptr;
    Item* assoc = nullptr;
    // param: a length parameter, `const N: usize`, which stands for an array's length, a
    // `length` type in an instance, and is a `usize` where it's a value (CLX-323).
    bool length_param = false;
    // array: the length parameter its length is, `N` in `[T; N]`, which makes it open, or null.
    Type* size = nullptr;
    std::uint32_t id = 0;    // a number unique to the type, for naming it in C
    std::string_view name;   // what messages call it
};

class Types {
public:
    explicit Types(Arena& arena);

    Type* error;
    Type* unit;
    Type* never;
    Type* bool_;
    Type* i8, *i16, *i32, *i64, *u8, *u16, *u32, *u64, *usize;
    Type* char_;
    Type* rune;
    Type* f32, *f64;
    Type* f32x4, *f32x8, *f64x2, *f64x4;
    Type* i32x4, *i32x8, *u32x4, *u32x8;
    Type* i64x2, *i64x4, *u64x2, *u64x4;
    Type* i16x8, *i16x16, *u16x8, *u16x16;
    Type* i8x16, *i8x32, *u8x16, *u8x32;
    Type* str;
    Type* string;
    Type* arena;
    Type* thread;
    Type* library;

    // The primitive named `name`, or null.
    Type* primitive(std::string_view name) const;
    Type* simd_of(Type* elem, std::uint64_t lanes) const;
    Type* simd_mask_of(const Type* t) const;
    Type* simd_unsigned_of(const Type* t) const;
    Type* simd_half_of(const Type* t) const;
    Type* make_struct(Item* item, std::string_view name);
    Type* make_enum(Item* item, std::string_view name);
    Type* array_of(Type* elem, std::uint64_t length);
    // `[T; N]`, whose length is the length parameter `size`, or what it stands for: a `length`
    // type makes the array of that length (CLX-323).
    Type* array_sized(Type* elem, Type* size);
    // The `length` type for `n`, a length parameter's argument.
    Type* length_of(std::uint64_t n);
    // A length parameter, `const N: usize`.
    Type* make_length_param(std::string_view name);
    Type* optional_of(Type* elem);
    Type* list_of(Type* elem);
    Type* deque_of(Type* elem);
    Type* slot_map_of(Type* elem);
    Type* handle_of(Type* elem);
    Type* heap_of(Type* elem);
    Type* box_of(Type* elem);
    Type* shared_of(Type* elem);
    Type* arena_list_of(Type* elem);
    Type* sender_of(Type* elem);
    Type* receiver_of(Type* elem);
    // `JavaHashMap<K, V>` and `OpenHashMap<K, V>`, and their sets, with their kinds (D105, D107).
    Type* map_of(Type* key, Type* value, TableKind table = TableKind::native);
    Type* set_of(Type* elem, TableKind table = TableKind::native);
    Type* tuple_of(const std::vector<Type*>& elems);
    Type* make_param(std::string_view name);
    Type* pointer_of(Type* elem, bool is_const);
    Type* fn_of(const std::vector<Type*>& params, const std::vector<std::uint8_t>& modes, Type* result, bool is_unsafe,
                bool c_abi = false);
    // A new closure's type, for the function `item`, called as `call`.
    Type* closure_of(Item* item, Type* call, std::string_view name);
    // `dyn I`, for the interface `iface`, or an instance of a generic one such as `Into<i64>`.
    Type* dyn_of(Item* iface, std::string_view name, bool open);
    // The function types made so far, in the order they were made.
    const std::vector<Type*>& fn_types() const { return fns_; }
    std::vector<Type*>& fn_types_mut() { return fns_; }
    // The arrays, optionals, tuples, lists, maps and sets made so far, in the order they were made.
    const std::vector<Type*>& compounds() const { return compounds_; }
    std::vector<Type*>& compounds_mut() { return compounds_; }

    // Enables locking and an internal arena while worker threads query/intern types concurrently.
    // Turning it off adopts all parallel allocations back into the main arena.
    void set_parallel(bool on);

private:
    struct PairHash {
        template <typename A, typename B>
        std::size_t operator()(const std::pair<A, B>& p) const noexcept {
            std::size_t h1 = std::hash<A>{}(p.first);
            std::size_t h2 = std::hash<B>{}(p.second);
            return h1 ^ (h2 + 0x9e3779b97f4a7c15ULL + (h1 << 6) + (h1 >> 2));
        }
    };
    struct TablePairHash {
        std::size_t operator()(const std::pair<Type*, TableKind>& p) const noexcept {
            std::size_t h1 = std::hash<Type*>{}(p.first);
            std::size_t h2 = static_cast<std::size_t>(p.second);
            return h1 ^ (h2 + 0x9e3779b97f4a7c15ULL + (h1 << 6) + (h1 >> 2));
        }
    };
    struct MapKeyHash {
        std::size_t operator()(const std::tuple<Type*, Type*, TableKind>& k) const noexcept {
            std::size_t h = std::hash<Type*>{}(std::get<0>(k));
            h ^= std::hash<Type*>{}(std::get<1>(k)) + 0x9e3779b97f4a7c15ULL + (h << 6) + (h >> 2);
            h ^= static_cast<std::size_t>(std::get<2>(k)) + 0x9e3779b97f4a7c15ULL + (h << 6) + (h >> 2);
            return h;
        }
    };
    struct TypeVecHash {
        std::size_t operator()(const std::vector<Type*>& v) const noexcept {
            std::size_t h = v.size();
            for (Type* t : v) h ^= std::hash<Type*>{}(t) + 0x9e3779b97f4a7c15ULL + (h << 6) + (h >> 2);
            return h;
        }
    };
    struct FnKeyHash {
        std::size_t operator()(
            const std::tuple<std::vector<Type*>, std::vector<std::uint8_t>, Type*, bool, bool>& k) const noexcept {
            std::size_t h = TypeVecHash{}(std::get<0>(k));
            for (std::uint8_t m : std::get<1>(k)) h ^= static_cast<std::size_t>(m) + 0x9e3779b97f4a7c15ULL + (h << 6) + (h >> 2);
            h ^= std::hash<Type*>{}(std::get<2>(k)) + 0x9e3779b97f4a7c15ULL + (h << 6) + (h >> 2);
            h ^= (static_cast<std::size_t>(std::get<3>(k)) << 1) | static_cast<std::size_t>(std::get<4>(k));
            return h;
        }
    };

    Arena& alloc() { return parallel_ ? par_arena_ : arena_; }
    Type* make(TypeKind kind, std::string_view name);
    Type* make_int(std::uint8_t bits, bool is_signed, std::string_view name);
    Type* make_simd(Type* elem, std::uint64_t lanes, std::string_view name);
    Type* array_of_locked(Type* elem, std::uint64_t length);
    Type* tuple_of_locked(const std::vector<Type*>& elems);

    Arena& arena_;
    Arena par_arena_;
    bool parallel_ = false;
    std::mutex mu_;
    std::uint32_t next_id_ = 1;
    std::vector<std::pair<std::string_view, Type*>> primitives_;
    std::unordered_map<std::pair<Type*, std::uint64_t>, Type*, PairHash> array_map_;
    std::unordered_map<std::pair<Type*, Type*>, Type*, PairHash> sized_map_;
    std::unordered_map<std::uint64_t, Type*> length_map_;
    std::unordered_map<Type*, Type*> optional_map_;
    std::unordered_map<Type*, Type*> list_map_;
    std::unordered_map<Type*, Type*> deque_map_;
    std::unordered_map<Type*, Type*> slot_map_map_;
    std::unordered_map<Type*, Type*> handle_map_;
    std::unordered_map<Type*, Type*> heap_map_;
    std::unordered_map<Type*, Type*> box_map_;
    std::unordered_map<Type*, Type*> shared_map_;
    std::unordered_map<Type*, Type*> arena_list_map_;
    std::unordered_map<Type*, Type*> sender_map_;
    std::unordered_map<Type*, Type*> receiver_map_;
    std::unordered_map<std::tuple<Type*, Type*, TableKind>, Type*, MapKeyHash> map_map_;
    std::unordered_map<std::pair<Type*, TableKind>, Type*, TablePairHash> set_map_;
    std::unordered_map<std::vector<Type*>, Type*, TypeVecHash> tuple_map_;
    std::unordered_map<std::pair<Type*, bool>, Type*, PairHash> pointer_map_;
    std::unordered_map<std::tuple<std::vector<Type*>, std::vector<std::uint8_t>, Type*, bool, bool>, Type*, FnKeyHash> fn_map_;
    std::unordered_map<Item*, Type*> dyn_map_;
    std::vector<Type*> compounds_;
    std::vector<Type*> fns_;
};

inline bool is_int(const Type* t) { return t->kind == TypeKind::int_; }
inline bool is_float(const Type* t) { return t->kind == TypeKind::float_; }
inline bool is_numeric(const Type* t) { return is_int(t) || is_float(t); }
inline bool is_simd(const Type* t) { return t->kind == TypeKind::simd; }
inline bool is_simd_float(const Type* t) { return t->kind == TypeKind::simd && t->elem->kind == TypeKind::float_; }
inline bool is_simd_int(const Type* t) { return t->kind == TypeKind::simd && t->elem->kind == TypeKind::int_; }
inline std::size_t simd_bytes(const Type* t) { return static_cast<std::size_t>(t->bits / 8) * static_cast<std::size_t>(t->length); }
// A type where a value is exactly some range of integers, for conversions: the integers, `char`
// and `rune`.
inline bool is_integral(const Type* t) {
    return t->kind == TypeKind::int_ || t->kind == TypeKind::char_ || t->kind == TypeKind::rune;
}
// Bad types never cause a second error.
inline bool is_bad(const Type* t) { return t->kind == TypeKind::error; }

// Whether the type owns no heap memory, so copying it is just copying its bytes (the derived
// property `Copy`). A value of any other type moves when it's assigned or passed to `own`, and
// is dropped at the end of its owner's scope. A generic parameter is `Copy` only with the bound.
bool is_copy(const Type* t);
// `Send` (D115): a value that can go from one region to another, in a message. Every type is,
// except one that is or holds a pointer or an arena list, and a generic parameter without the
// bound.
bool is_send(const Type* t);
// Whether a read parameter of the type is passed as a pointer, since copying it could be costly.
bool is_view_type(const Type* t);

}  // namespace calx
