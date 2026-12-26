#include "types.h"

#include "ast.h"

namespace calx {

Types::Types(Arena& arena) : arena_(arena) {
    error = make(TypeKind::error, "{error}");
    unit = make(TypeKind::unit, "()");
    never = make(TypeKind::never, "never");
    bool_ = make(TypeKind::bool_, "bool");
    i8 = make_int(8, true, "i8");
    i16 = make_int(16, true, "i16");
    i32 = make_int(32, true, "i32");
    i64 = make_int(64, true, "i64");
    u8 = make_int(8, false, "u8");
    u16 = make_int(16, false, "u16");
    u32 = make_int(32, false, "u32");
    u64 = make_int(64, false, "u64");
    usize = make_int(64, false, "usize");
    usize->is_usize = true;
    char_ = make(TypeKind::char_, "char");
    char_->bits = 16;
    rune = make(TypeKind::rune, "rune");
    rune->bits = 32;
    f32 = make(TypeKind::float_, "f32");
    f32->bits = 32;
    f64 = make(TypeKind::float_, "f64");
    f64->bits = 64;
    f32x4 = make_simd(f32, 4, "f32x4");
    f32x8 = make_simd(f32, 8, "f32x8");
    f64x2 = make_simd(f64, 2, "f64x2");
    f64x4 = make_simd(f64, 4, "f64x4");
    i32x4 = make_simd(i32, 4, "i32x4");
    i32x8 = make_simd(i32, 8, "i32x8");
    u32x4 = make_simd(u32, 4, "u32x4");
    u32x8 = make_simd(u32, 8, "u32x8");
    i64x2 = make_simd(i64, 2, "i64x2");
    i64x4 = make_simd(i64, 4, "i64x4");
    u64x2 = make_simd(u64, 2, "u64x2");
    u64x4 = make_simd(u64, 4, "u64x4");
    i16x8 = make_simd(i16, 8, "i16x8");
    i16x16 = make_simd(i16, 16, "i16x16");
    u16x8 = make_simd(u16, 8, "u16x8");
    u16x16 = make_simd(u16, 16, "u16x16");
    i8x16 = make_simd(i8, 16, "i8x16");
    i8x32 = make_simd(i8, 32, "i8x32");
    u8x16 = make_simd(u8, 16, "u8x16");
    u8x32 = make_simd(u8, 32, "u8x32");
    str = make(TypeKind::str, "str");
    string = make(TypeKind::string, "String");
    this->arena = make(TypeKind::arena, "Arena");
    thread = make(TypeKind::thread, "Thread");
    library = make(TypeKind::library, "Library");
    for (Type* t : {bool_, i8, i16, i32, i64, u8, u16, u32, u64, usize, char_, rune, f32, f64,
                    f32x4, f32x8, f64x2, f64x4, i32x4, i32x8, u32x4, u32x8,
                    i64x2, i64x4, u64x2, u64x4, i16x8, i16x16, u16x8, u16x16,
                    i8x16, i8x32, u8x16, u8x32, str, string}) {
        primitives_.push_back({t->name, t});
    }
}

void Types::set_parallel(bool on) {
    parallel_ = on;
    if (!on) arena_.adopt(std::move(par_arena_));
}

Type* Types::make(TypeKind kind, std::string_view name) {
    Type* t = alloc().make<Type>();
    t->kind = kind;
    t->name = name;
    t->id = next_id_++;
    return t;
}

Type* Types::make_int(std::uint8_t bits, bool is_signed, std::string_view name) {
    Type* t = make(TypeKind::int_, name);
    t->bits = bits;
    t->is_signed = is_signed;
    return t;
}

Type* Types::make_simd(Type* elem, std::uint64_t lanes, std::string_view name) {
    Type* t = make(TypeKind::simd, name);
    t->elem = elem;
    t->length = lanes;
    t->bits = elem->bits;
    t->is_signed = elem->is_signed;
    return t;
}

Type* Types::simd_of(Type* elem, std::uint64_t lanes) const {
    for (const auto& [n, t] : primitives_) {
        if (t->kind == TypeKind::simd && t->elem == elem && t->length == lanes) return t;
    }
    return nullptr;
}

Type* Types::simd_mask_of(const Type* t) const {
    if (!t || t->kind != TypeKind::simd) return nullptr;
    Type* s = t->bits == 8 ? i8 : t->bits == 16 ? i16 : t->bits == 32 ? i32 : i64;
    return simd_of(s, t->length);
}

Type* Types::simd_unsigned_of(const Type* t) const {
    if (!t || t->kind != TypeKind::simd) return nullptr;
    Type* u = t->bits == 8 ? u8 : t->bits == 16 ? u16 : t->bits == 32 ? u32 : u64;
    return simd_of(u, t->length);
}

Type* Types::simd_half_of(const Type* t) const {
    if (!t || t->kind != TypeKind::simd || simd_bytes(t) != 32) return nullptr;
    return simd_of(t->elem, t->length / 2);
}

Type* Types::primitive(std::string_view name) const {
    for (const auto& [n, t] : primitives_) {
        if (n == name) return t;
    }
    return nullptr;
}

Type* Types::make_struct(Item* item, std::string_view name) {
    std::unique_lock<std::mutex> lock(mu_, std::defer_lock);
    if (parallel_) lock.lock();
    Type* t = make(TypeKind::struct_, name);
    t->item = item;
    return t;
}

Type* Types::array_of_locked(Type* elem, std::uint64_t length) {
    auto key = std::make_pair(elem, length);
    auto it = array_map_.find(key);
    if (it != array_map_.end()) return it->second;
    std::string name = "[" + std::string(elem->name) + "; " + std::to_string(length) + "]";
    Type* t = make(TypeKind::array, alloc().copy(name));
    t->elem = elem;
    t->length = length;
    t->open = elem->open;
    t->has_pointer = elem->has_pointer;
    t->scoped = elem->scoped;
    array_map_.emplace(key, t);
    compounds_.push_back(t);
    return t;
}

Type* Types::array_of(Type* elem, std::uint64_t length) {
    std::unique_lock<std::mutex> lock(mu_, std::defer_lock);
    if (parallel_) lock.lock();
    return array_of_locked(elem, length);
}

Type* Types::array_sized(Type* elem, Type* size) {
    std::unique_lock<std::mutex> lock(mu_, std::defer_lock);
    if (parallel_) lock.lock();
    if (size->kind == TypeKind::length) return array_of_locked(elem, size->length);
    auto key = std::make_pair(elem, size);
    auto it = sized_map_.find(key);
    if (it != sized_map_.end()) return it->second;
    std::string name = "[" + std::string(elem->name) + "; " + std::string(size->name) + "]";
    Type* t = make(TypeKind::array, alloc().copy(name));
    t->elem = elem;
    t->size = size;
    t->open = true;
    t->has_pointer = elem->has_pointer;
    t->scoped = elem->scoped;
    sized_map_.emplace(key, t);
    compounds_.push_back(t);
    return t;
}

Type* Types::length_of(std::uint64_t n) {
    std::unique_lock<std::mutex> lock(mu_, std::defer_lock);
    if (parallel_) lock.lock();
    auto it = length_map_.find(n);
    if (it != length_map_.end()) return it->second;
    Type* t = make(TypeKind::length, alloc().copy(std::to_string(n)));
    t->length = n;
    length_map_.emplace(n, t);
    return t;
}

Type* Types::make_length_param(std::string_view name) {
    std::unique_lock<std::mutex> lock(mu_, std::defer_lock);
    if (parallel_) lock.lock();
    Type* t = make(TypeKind::param, name);
    t->open = true;
    t->length_param = true;
    return t;
}

Type* Types::make_enum(Item* item, std::string_view name) {
    std::unique_lock<std::mutex> lock(mu_, std::defer_lock);
    if (parallel_) lock.lock();
    Type* t = make(TypeKind::enum_, name);
    t->item = item;
    return t;
}

Type* Types::optional_of(Type* elem) {
    std::unique_lock<std::mutex> lock(mu_, std::defer_lock);
    if (parallel_) lock.lock();
    auto it = optional_map_.find(elem);
    if (it != optional_map_.end()) return it->second;
    // `(fn() -> i32)?`, since `fn() -> i32?` gives back an optional.
    std::string name = elem->kind == TypeKind::fn_ ? "(" + std::string(elem->name) + ")?" : std::string(elem->name) + "?";
    Type* t = make(TypeKind::optional, alloc().copy(name));
    t->elem = elem;
    t->open = elem->open;
    t->has_pointer = elem->has_pointer;
    t->scoped = elem->scoped;
    optional_map_.emplace(elem, t);
    compounds_.push_back(t);
    return t;
}

Type* Types::list_of(Type* elem) {
    std::unique_lock<std::mutex> lock(mu_, std::defer_lock);
    if (parallel_) lock.lock();
    auto it = list_map_.find(elem);
    if (it != list_map_.end()) return it->second;
    Type* t = make(TypeKind::list, alloc().copy("List<" + std::string(elem->name) + ">"));
    t->elem = elem;
    t->open = elem->open;
    t->has_pointer = elem->has_pointer;
    t->scoped = elem->scoped;
    list_map_.emplace(elem, t);
    compounds_.push_back(t);
    return t;
}

Type* Types::heap_of(Type* elem) {
    std::unique_lock<std::mutex> lock(mu_, std::defer_lock);
    if (parallel_) lock.lock();
    auto it = heap_map_.find(elem);
    if (it != heap_map_.end()) return it->second;
    Type* t = make(TypeKind::list, alloc().copy("PriorityQueue<" + std::string(elem->name) + ">"));
    t->heap = true;
    t->elem = elem;
    t->open = elem->open;
    t->has_pointer = elem->has_pointer;
    t->scoped = elem->scoped;
    heap_map_.emplace(elem, t);
    compounds_.push_back(t);
    return t;
}

Type* Types::box_of(Type* elem) {
    std::unique_lock<std::mutex> lock(mu_, std::defer_lock);
    if (parallel_) lock.lock();
    auto it = box_map_.find(elem);
    if (it != box_map_.end()) return it->second;
    Type* t = make(TypeKind::list, alloc().copy("Box<" + std::string(elem->name) + ">"));
    t->boxed = true;
    t->elem = elem;
    t->open = elem->open;
    t->has_pointer = elem->has_pointer;
    t->scoped = elem->scoped;
    box_map_.emplace(elem, t);
    compounds_.push_back(t);
    return t;
}

Type* Types::shared_of(Type* elem) {
    std::unique_lock<std::mutex> lock(mu_, std::defer_lock);
    if (parallel_) lock.lock();
    auto it = shared_map_.find(elem);
    if (it != shared_map_.end()) return it->second;
    Type* t = make(TypeKind::list, alloc().copy("Shared<" + std::string(elem->name) + ">"));
    t->boxed = true;
    t->shared = true;
    t->elem = elem;
    t->open = elem->open;
    t->has_pointer = elem->has_pointer;
    t->scoped = elem->scoped;
    shared_map_.emplace(elem, t);
    compounds_.push_back(t);
    return t;
}

Type* Types::arena_list_of(Type* elem) {
    std::unique_lock<std::mutex> lock(mu_, std::defer_lock);
    if (parallel_) lock.lock();
    auto it = arena_list_map_.find(elem);
    if (it != arena_list_map_.end()) return it->second;
    Type* t = make(TypeKind::list, alloc().copy("ArenaList<" + std::string(elem->name) + ">"));
    t->arena_list = true;
    t->scoped = true;
    t->elem = elem;
    t->open = elem->open;
    t->has_pointer = elem->has_pointer;
    arena_list_map_.emplace(elem, t);
    compounds_.push_back(t);
    return t;
}

Type* Types::deque_of(Type* elem) {
    std::unique_lock<std::mutex> lock(mu_, std::defer_lock);
    if (parallel_) lock.lock();
    auto it = deque_map_.find(elem);
    if (it != deque_map_.end()) return it->second;
    Type* t = make(TypeKind::deque, alloc().copy("Deque<" + std::string(elem->name) + ">"));
    t->elem = elem;
    t->open = elem->open;
    t->has_pointer = elem->has_pointer;
    t->scoped = elem->scoped;
    deque_map_.emplace(elem, t);
    compounds_.push_back(t);
    return t;
}

Type* Types::slot_map_of(Type* elem) {
    std::unique_lock<std::mutex> lock(mu_, std::defer_lock);
    if (parallel_) lock.lock();
    auto it = slot_map_map_.find(elem);
    if (it != slot_map_map_.end()) return it->second;
    Type* t = make(TypeKind::slot_map, alloc().copy("SlotMap<" + std::string(elem->name) + ">"));
    t->elem = elem;
    t->open = elem->open;
    t->has_pointer = elem->has_pointer;
    t->scoped = elem->scoped;
    slot_map_map_.emplace(elem, t);
    compounds_.push_back(t);
    return t;
}

// A handle is two numbers whatever its values are, so it's not a compound with glue of its own,
// and it holds nothing of its type's: no pointer, and nothing scoped.
Type* Types::handle_of(Type* elem) {
    std::unique_lock<std::mutex> lock(mu_, std::defer_lock);
    if (parallel_) lock.lock();
    auto it = handle_map_.find(elem);
    if (it != handle_map_.end()) return it->second;
    Type* t = make(TypeKind::handle, alloc().copy("Handle<" + std::string(elem->name) + ">"));
    t->elem = elem;
    t->open = elem->open;
    handle_map_.emplace(elem, t);
    return t;
}

// A queue's ends are handles to the runtime's queue, the same C type whatever the messages are,
// so they aren't compounds with glue of their own.
Type* Types::sender_of(Type* elem) {
    std::unique_lock<std::mutex> lock(mu_, std::defer_lock);
    if (parallel_) lock.lock();
    auto it = sender_map_.find(elem);
    if (it != sender_map_.end()) return it->second;
    Type* t = make(TypeKind::sender, alloc().copy("Sender<" + std::string(elem->name) + ">"));
    t->elem = elem;
    t->open = elem->open;
    sender_map_.emplace(elem, t);
    return t;
}

Type* Types::receiver_of(Type* elem) {
    std::unique_lock<std::mutex> lock(mu_, std::defer_lock);
    if (parallel_) lock.lock();
    auto it = receiver_map_.find(elem);
    if (it != receiver_map_.end()) return it->second;
    Type* t = make(TypeKind::receiver, alloc().copy("Receiver<" + std::string(elem->name) + ">"));
    t->elem = elem;
    t->open = elem->open;
    receiver_map_.emplace(elem, t);
    return t;
}

Type* Types::map_of(Type* key, Type* value, TableKind table) {
    std::unique_lock<std::mutex> lock(mu_, std::defer_lock);
    if (parallel_) lock.lock();
    auto k = std::make_tuple(key, value, table);
    auto it = map_map_.find(k);
    if (it != map_map_.end()) return it->second;
    Type* entry = tuple_of_locked({key, value});
    const char* name = table == TableKind::java       ? "JavaHashMap<"
                       : table == TableKind::fastutil ? "OpenHashMap<"
                       : table == TableKind::linked   ? "LinkedMap<"
                       : table == TableKind::sorted   ? "SortedMap<"
                                                      : "Map<";
    Type* t = make(TypeKind::map, alloc().copy(std::string(name) + std::string(key->name) + ", " + std::string(value->name) + ">"));
    t->table = table;
    t->key = key;
    t->elem = value;
    t->entry = entry;
    t->open = key->open || value->open;
    t->has_pointer = key->has_pointer || value->has_pointer;
    t->scoped = key->scoped || value->scoped;
    map_map_.emplace(k, t);
    compounds_.push_back(t);
    return t;
}

Type* Types::set_of(Type* elem, TableKind table) {
    std::unique_lock<std::mutex> lock(mu_, std::defer_lock);
    if (parallel_) lock.lock();
    auto k = std::make_pair(elem, table);
    auto it = set_map_.find(k);
    if (it != set_map_.end()) return it->second;
    const char* name = table == TableKind::java       ? "JavaHashSet<"
                       : table == TableKind::fastutil ? "OpenHashSet<"
                       : table == TableKind::linked   ? "LinkedSet<"
                       : table == TableKind::sorted   ? "SortedSet<"
                                                      : "Set<";
    Type* t = make(TypeKind::set, alloc().copy(std::string(name) + std::string(elem->name) + ">"));
    t->table = table;
    t->elem = elem;
    t->open = elem->open;
    t->has_pointer = elem->has_pointer;
    t->scoped = elem->scoped;
    set_map_.emplace(k, t);
    compounds_.push_back(t);
    return t;
}

Type* Types::tuple_of_locked(const std::vector<Type*>& elems) {
    auto it = tuple_map_.find(elems);
    if (it != tuple_map_.end()) return it->second;
    std::string name = "(";
    for (std::size_t i = 0; i < elems.size(); i++) {
        if (i) name += ", ";
        name += elems[i]->name;
    }
    name += ")";
    Type* t = make(TypeKind::tuple, alloc().copy(name));
    t->elems = alloc().copy(elems);
    for (Type* e : elems) {
        t->open = t->open || e->open;
        t->has_pointer = t->has_pointer || e->has_pointer;
        t->scoped = t->scoped || e->scoped;
    }
    tuple_map_.emplace(elems, t);
    compounds_.push_back(t);
    return t;
}

Type* Types::tuple_of(const std::vector<Type*>& elems) {
    std::unique_lock<std::mutex> lock(mu_, std::defer_lock);
    if (parallel_) lock.lock();
    return tuple_of_locked(elems);
}

Type* Types::make_param(std::string_view name) {
    std::unique_lock<std::mutex> lock(mu_, std::defer_lock);
    if (parallel_) lock.lock();
    Type* t = make(TypeKind::param, name);
    t->open = true;
    return t;
}

Type* Types::pointer_of(Type* elem, bool is_const) {
    std::unique_lock<std::mutex> lock(mu_, std::defer_lock);
    if (parallel_) lock.lock();
    auto key = std::make_pair(elem, is_const);
    auto it = pointer_map_.find(key);
    if (it != pointer_map_.end()) return it->second;
    Type* t = make(TypeKind::pointer, alloc().copy((is_const ? "*const " : "*") + std::string(elem->name)));
    t->elem = elem;
    t->is_const = is_const;
    t->open = elem->open;
    t->has_pointer = true;
    pointer_map_.emplace(key, t);
    return t;
}

// A function value is the function's address, whatever it takes, so only `open` comes from its
// parts: it holds no pointer, nothing scoped and nothing to free.
Type* Types::fn_of(const std::vector<Type*>& params, const std::vector<std::uint8_t>& modes, Type* result, bool is_unsafe,
                   bool c_abi) {
    std::unique_lock<std::mutex> lock(mu_, std::defer_lock);
    if (parallel_) lock.lock();
    if (c_abi) is_unsafe = true;
    auto key = std::make_tuple(params, modes, result, is_unsafe, c_abi);
    auto it = fn_map_.find(key);
    if (it != fn_map_.end()) return it->second;
    std::string name = c_abi ? "extern \"C\" fn(" : is_unsafe ? "unsafe fn(" : "fn(";
    for (std::size_t i = 0; i < params.size(); i++) {
        if (i) name += ", ";
        if (modes[i] == 1) name += "mut ";
        if (modes[i] == 2) name += "own ";
        name += params[i]->name;
    }
    name += ")";
    if (result->is_result && result->args.size() == 2 && result->args[0]->kind == TypeKind::unit) {
        name += " ! " + std::string(result->args[1]->name);  // `fn() ! E`, as a function is declared
    } else if (result->kind != TypeKind::unit) {
        name += " -> " + std::string(result->name);
    }
    Type* t = make(TypeKind::fn_, alloc().copy(name));
    t->elems = alloc().copy(params);
    t->modes = alloc().copy(modes);
    t->elem = result;
    t->unsafe_fn = is_unsafe;
    t->c_abi = c_abi;
    t->open = result->open;
    for (Type* p : params) t->open = t->open || p->open;
    fn_map_.emplace(std::move(key), t);
    fns_.push_back(t);
    return t;
}

Type* Types::closure_of(Item* item, Type* call, std::string_view name) {
    std::unique_lock<std::mutex> lock(mu_, std::defer_lock);
    if (parallel_) lock.lock();
    Type* t = make(TypeKind::closure, alloc().copy(name));
    t->item = item;
    t->call = call;
    t->open = call->open;
    return t;
}

Type* Types::dyn_of(Item* iface, std::string_view name, bool open) {
    std::unique_lock<std::mutex> lock(mu_, std::defer_lock);
    if (parallel_) lock.lock();
    auto it = dyn_map_.find(iface);
    if (it != dyn_map_.end()) return it->second;
    Type* t = make(TypeKind::dyn, name);
    t->item = iface;
    t->open = open;
    dyn_map_.emplace(iface, t);
    compounds_.push_back(t);
    return t;
}

bool is_view_type(const Type* t) {
    switch (t->kind) {
        case TypeKind::struct_: case TypeKind::array: case TypeKind::tuple: case TypeKind::string:
        case TypeKind::list: case TypeKind::deque: case TypeKind::map: case TypeKind::set: case TypeKind::param:
        case TypeKind::arena: case TypeKind::sender: case TypeKind::receiver: case TypeKind::thread:
        case TypeKind::library: case TypeKind::dyn: case TypeKind::slot_map:
            return true;
        case TypeKind::enum_: return t->has_data;
        case TypeKind::optional: return is_view_type(t->elem);
        default: return false;
    }
}

namespace {

// The structs and enums a walk over a type has gone into. Each is gone into once: the walks
// stop at the first type that answers the question, so one seen again either answered nothing
// or is being gone into, as a type that holds itself through a list is. Without it a walk over
// types that hold each other takes a path for each way down, which for a JSON tree and a text
// component took minutes.
// The first few are kept in place, since most walks see few and `is_copy` is asked often.
struct Seen {
    const Item* first[16];
    int n = 0;
    std::vector<const Item*> rest;

    // False if `t` was gone into already.
    bool enter(const Type* t) {
        const Item* item = t->item;
        for (int i = 0; i < n; i++) {
            if (first[i] == item) return false;
        }
        for (const Item* p : rest) {
            if (p == item) return false;
        }
        if (n < 16) first[n++] = item;
        else rest.push_back(item);
        return true;
    }

    bool has_generic(const Item* g) const {
        if (!g) return false;
        for (int i = 0; i < n; i++) {
            if (first[i] == g || first[i]->origin == g) return true;
        }
        for (const Item* p : rest) {
            if (p == g || p->origin == g) return true;
        }
        return false;
    }
};

// A struct that holds itself is an error found later; the depth stops the walk before then.
bool copy_walk(const Type* t, int depth, Seen& seen) {
    if (depth > 64) return true;
    if (t->kind == TypeKind::struct_ || t->kind == TypeKind::enum_) {
        if (!t->item->resolved && seen.has_generic(t->generic)) return true;
        if (!seen.enter(t)) return true;
    }
    switch (t->kind) {
        case TypeKind::string: case TypeKind::list: case TypeKind::deque: case TypeKind::map: case TypeKind::set:
        case TypeKind::arena: case TypeKind::sender: case TypeKind::receiver: case TypeKind::thread:
        case TypeKind::library: case TypeKind::dyn: case TypeKind::slot_map: return false;
        case TypeKind::param: return t->copy_bound;
        case TypeKind::array: case TypeKind::optional: return copy_walk(t->elem, depth + 1, seen);
        case TypeKind::tuple:
            for (const Type* e : t->elems) {
                if (!copy_walk(e, depth + 1, seen)) return false;
            }
            return true;
        case TypeKind::struct_: {
            // A handle stands for something of the system's, so copying its bytes would make two.
            if (t->item->is_handle) return false;
            const Item* s = t->item->resolved ? t->item : t->generic ? t->generic : t->item;
            for (const FieldDecl& f : s->fields) {
                if (f.resolved && !copy_walk(f.resolved, depth + 1, seen)) return false;
            }
            return true;
        }
        case TypeKind::enum_: {
            const Item* en = t->item->resolved ? t->item : t->generic ? t->generic : t->item;
            for (const VariantDecl& v : en->variants) {
                for (const Type* x : v.types) {
                    if (!copy_walk(x, depth + 1, seen)) return false;
                }
            }
            return true;
        }
        default: return true;
    }
}

bool send_walk(const Type* t, int depth, Seen& seen) {
    if (depth > 64) return true;
    if (t->kind == TypeKind::struct_ || t->kind == TypeKind::enum_) {
        if (!t->item->resolved && seen.has_generic(t->generic)) return true;
        if (!seen.enter(t)) return true;
    }
    if (t->has_pointer || t->scoped) return false;
    switch (t->kind) {
        case TypeKind::pointer: return false;
        case TypeKind::closure: return false;  // it reads its captures where they are
        case TypeKind::dyn: return false;      // what it holds could be anything
        case TypeKind::param: return t->send_bound;
        case TypeKind::array: case TypeKind::optional: case TypeKind::list: case TypeKind::deque: case TypeKind::set:
        case TypeKind::slot_map:
            return send_walk(t->elem, depth + 1, seen);
        case TypeKind::map: return send_walk(t->key, depth + 1, seen) && send_walk(t->elem, depth + 1, seen);
        case TypeKind::tuple:
            for (const Type* e : t->elems) {
                if (!send_walk(e, depth + 1, seen)) return false;
            }
            return true;
        case TypeKind::struct_: {
            // `unsafe impl Send for S {}` (CLX-333): the code vouches for what its pointers point at.
            // `unsafe impl<T: Send> Send for S<T> {}` does it for the types that are `Send` themselves.
            if (t->generic ? t->generic->send_vouched : t->item->send_vouched) {
                for (std::size_t i = 0; i < t->args.size(); i++) {
                    if (t->generic && t->generic->type_params[i]->length_param) continue;
                    if (!send_walk(t->args[i], depth + 1, seen)) return false;
                }
                return true;
            }
            const Item* s = t->item->resolved ? t->item : t->generic ? t->generic : t->item;
            for (const FieldDecl& f : s->fields) {
                if (f.resolved && !send_walk(f.resolved, depth + 1, seen)) return false;
            }
            return true;
        }
        case TypeKind::enum_: {
            const Item* en = t->item->resolved ? t->item : t->generic ? t->generic : t->item;
            for (const VariantDecl& v : en->variants) {
                for (const Type* x : v.types) {
                    if (!send_walk(x, depth + 1, seen)) return false;
                }
            }
            return true;
        }
        default: return true;
    }
}

}  // namespace

bool is_copy(const Type* t) {
    Seen seen;
    return copy_walk(t, 0, seen);
}

bool is_send(const Type* t) {
    Seen seen;
    return send_walk(t, 0, seen);
}

}  // namespace calx
