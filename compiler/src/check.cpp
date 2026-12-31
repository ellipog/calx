#include "check.h"
#include "jobs.h"
#include "contracts.h"
#include "effects.h"
#include "moves.h"

#include <algorithm>
#include <atomic>
#include <cctype>
#include <chrono>
#include <cmath>
#include <condition_variable>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <filesystem>
#include <functional>
#include <map>
#include <memory>
#include <mutex>
#include <string>
#include <thread>
#include <unordered_map>
#include <unordered_set>

namespace calx {

// Names provided by <stdint.h>, including macros a header would expand in a declaration.
static bool c_limit(std::string_view n) {
    std::size_t end = n.rfind('_');
    if (end == std::string_view::npos) return false;
    std::string_view last = n.substr(end + 1), first = n.substr(0, end);
    if (last != "MIN" && last != "MAX" && last != "C") return false;
    if (first == "SIZE") return last == "MAX";
    if (first == "PTRDIFF" || first == "WCHAR" || first == "WINT" || first == "SIG_ATOMIC") return last != "C";
    if (first.starts_with('U')) {
        if (last == "MIN") return false;
        first.remove_prefix(1);
    }
    if (!first.starts_with("INT")) return false;
    first.remove_prefix(3);
    if (first == "MAX") return true;
    if (last != "C") {
        if (first == "PTR") return true;
        if (first.starts_with("_LEAST")) first.remove_prefix(6);
        else if (first.starts_with("_FAST")) first.remove_prefix(5);
    }
    return first == "8" || first == "16" || first == "32" || first == "64";
}

CWord c_word_kind(std::string_view s) {
    static const std::unordered_map<std::string_view, CWord> words = [] {
        std::unordered_map<std::string_view, CWord> all;
        for (std::string_view w :
             {"auto", "break", "case", "char", "const", "continue", "default", "do", "double", "else", "enum", "extern", "float",
              "for", "goto", "if", "inline", "int", "long", "register", "restrict", "return", "short", "signed", "sizeof", "static",
              "struct", "switch", "typedef", "union", "unsigned", "void", "volatile", "while", "bool", "true", "false", "_Bool",
              "_Complex", "_Imaginary", "_Alignas", "_Alignof", "_Atomic", "_Generic", "_Noreturn", "_Static_assert",
              "_Thread_local", "asm", "typeof", "main", "unix", "linux", "i386"}) all.emplace(w, CWord::c);
        for (std::string_view w :
             {"alignas", "alignof", "and", "and_eq", "bitand", "bitor", "catch", "char8_t", "char16_t", "char32_t", "class", "co_await",
              "co_return", "co_yield", "compl", "concept", "const_cast", "consteval", "constexpr", "constinit", "decltype", "delete",
              "dynamic_cast", "explicit", "export", "friend", "mutable", "namespace", "new", "noexcept", "not", "not_eq", "nullptr",
              "operator", "or", "or_eq", "private", "protected", "public", "reinterpret_cast", "requires", "static_assert",
              "static_cast", "template", "this", "thread_local", "throw", "try", "typeid", "typename", "using", "virtual", "xor",
              "xor_eq"}) all.emplace(w, CWord::cpp);
        for (std::string_view w : {"size_t", "ptrdiff_t", "wchar_t", "max_align_t", "nullptr_t", "NULL", "offsetof", "intptr_t",
                                   "uintptr_t", "intmax_t", "uintmax_t"}) all.emplace(w, CWord::type);
        return all;
    }();
    if (auto w = words.find(s); w != words.end()) return w->second;
    if (c_limit(s)) return CWord::type;
    // `uint32_t`, `int_least8_t`, `int_fast16_t`.
    if (s.size() > 2 && s.substr(s.size() - 2) == "_t") {
        std::string_view n = s.substr(0, s.size() - 2);
        if (n.substr(0, 1) == "u") n.remove_prefix(1);
        if (n.substr(0, 3) == "int") {
            n.remove_prefix(3);
            if (n.substr(0, 6) == "_least") n.remove_prefix(6);
            else if (n.substr(0, 5) == "_fast") n.remove_prefix(5);
            if (n == "8" || n == "16" || n == "32" || n == "64") return CWord::type;
        }
    }
    return CWord::none;
}

std::string c_constant(std::string_view name) {
    auto lower = [](char c) { return std::islower(static_cast<unsigned char>(c)) || std::isdigit(static_cast<unsigned char>(c)); };
    auto upper = [](char c) { return std::isupper(static_cast<unsigned char>(c)) != 0; };
    std::string out;
    for (std::size_t i = 0; i < name.size(); i++) {
        // A capital starts a word after a small letter, and before one: `HTTPServer` is HTTP_SERVER.
        if (i > 0 && upper(name[i]) && (lower(name[i - 1]) || (upper(name[i - 1]) && i + 1 < name.size() &&
                                                                std::islower(static_cast<unsigned char>(name[i + 1]))))) {
            out += '_';
        }
        out += static_cast<char>(std::toupper(static_cast<unsigned char>(name[i])));
    }
    return out;
}

namespace {

// Reusable worker pool scoped to a single `Checker::check()` run so Windows doesn't spawn and
// tear down dozens of OS threads on every qualify / check / instantiation / move wave.
class CheckPool {
public:
    ~CheckPool() {
        if (threads_.empty()) return;
        {
            std::lock_guard<std::mutex> lk(mu_);
            stop_ = true;
            gen_++;
        }
        cv_work_.notify_all();
        for (auto& th : threads_) th.join();
    }

    // Runs `fn(worker_id)` on `nt` workers (`0..nt-1`); the caller runs worker `0`.
    void run(unsigned nt, const std::function<void(unsigned)>& fn) {
        if (nt <= 1) {
            fn(0);
            return;
        }
        ensure(nt - 1);
        {
            std::lock_guard<std::mutex> lk(mu_);
            fn_ = &fn;
            active_ = nt;
            done_ = 0;
            gen_++;
        }
        cv_work_.notify_all();
        fn(0);
        std::unique_lock<std::mutex> lk(mu_);
        cv_done_.wait(lk, [&] { return done_ == nt - 1; });
        fn_ = nullptr;
    }

private:
    void ensure(unsigned bg_needed) {
        while (threads_.size() < bg_needed) {
            unsigned wid = static_cast<unsigned>(threads_.size()) + 1;
            threads_.emplace_back([this, wid] {
                std::uint64_t seen = 0;
                for (;;) {
                    const std::function<void(unsigned)>* fn = nullptr;
                    bool participate = false;
                    {
                        std::unique_lock<std::mutex> lk(mu_);
                        cv_work_.wait(lk, [&] { return gen_ != seen; });
                        seen = gen_;
                        if (stop_) return;
                        if (wid < active_) {
                            fn = fn_;
                            participate = true;
                        }
                    }
                    if (participate) {
                        (*fn)(wid);
                        std::lock_guard<std::mutex> lk(mu_);
                        if (++done_ == active_ - 1) cv_done_.notify_one();
                    }
                }
            });
        }
    }

    std::vector<std::thread> threads_;
    std::mutex mu_;
    std::condition_variable cv_work_;
    std::condition_variable cv_done_;
    const std::function<void(unsigned)>* fn_ = nullptr;
    unsigned active_ = 0;
    unsigned done_ = 0;
    std::uint64_t gen_ = 0;
    bool stop_ = false;
};

std::string q(std::string_view s) { return "`" + std::string(s) + "`"; }

bool starts_with_underscore(std::string_view s) { return !s.empty() && s[0] == '_'; }

// The integers a type's values are, for deciding which conversions are exact. Every such range
// contains 0, so it's the magnitude of its minimum and its maximum.
struct IntRange {
    std::uint64_t neg;  // the minimum is -neg
    std::uint64_t pos;  // the maximum
};

// `usize` is judged at both its widths (D63): as a source it may be 64 bits wide, and as a target
// it may be only 32.
IntRange source_range(const Type* t) {
    if (t->kind == TypeKind::char_) return {0, 0xFFFF};
    if (t->kind == TypeKind::rune) return {0, 0x10FFFF};
    if (t->is_usize) return {0, UINT64_MAX};
    if (t->is_signed) return {std::uint64_t{1} << (t->bits - 1), (std::uint64_t{1} << (t->bits - 1)) - 1};
    return {0, t->bits == 64 ? UINT64_MAX : (std::uint64_t{1} << t->bits) - 1};
}

IntRange target_range(const Type* t) {
    if (t->is_usize) return {0, 0xFFFFFFFFu};
    return source_range(t);
}

// Whether every value of `from` is exactly a value of `to`.
bool exact_conversion(const Type* from, const Type* to) {
    if (from == to) return true;
    if (is_integral(from) && is_integral(to)) {
        // A rune can't be a surrogate, so only bytes convert to one exactly.
        if (to->kind == TypeKind::rune) return from->kind == TypeKind::int_ && from->bits == 8 && !from->is_signed;
        IntRange a = source_range(from), b = target_range(to);
        return a.neg <= b.neg && a.pos <= b.pos;
    }
    if (is_integral(from) && is_float(to)) {
        IntRange a = source_range(from);
        std::uint64_t limit = std::uint64_t{1} << (to->bits == 32 ? 24 : 53);
        return a.neg <= limit && a.pos <= limit;
    }
    if (is_float(from) && is_float(to)) return from->bits < to->bits;
    return false;
}

struct LoopCtx {
    std::uint32_t id;
    bool is_loop;        // `loop`, which can break with a value
    bool stmt;           // a `loop` whose value isn't used
    Type* expected;      // `loop` used as a value: the type wanted
    Type* break_type;    // the type of the breaks so far
    bool has_break;
    bool parallel = false;  // a `parallel for`, which runs every iteration
};

// A closure whose body is being checked (CLX-98): its function, where its own locals start in
// `visible_`, and what it captures, in the order it first names them. Passed to an `FnMut` bound,
// it may change what it captures (CLX-161), and `changed` is what it does change.
struct ClosureCtx {
    Item* item;
    std::size_t mark;
    std::vector<Local*> captures;
    bool may_change = false;
    std::vector<Local*> changed;
    std::vector<Expr*> writes;
    std::uint8_t isolate = 0;  // given to std.panic's `isolate` (1) or `isolate_unsafe` (3) (CLX-535)
};

// A `parallel for` whose body is being checked (D21).
struct ParLoop {
    Stmt* s = nullptr;
    Local* index = nullptr;                   // the loop variable, for a loop over a range
    Local* element = nullptr;                 // the loop variable, for a loop over elements
    std::unordered_set<const Local*> outer;   // the locals visible before the loop
    std::unordered_set<const Expr*> writes;   // the places rooted at those that the body changes
};

enum class BlockUse { stmt, value, fn_body };

inline void mark_used(bool& b) {
    std::atomic_ref<bool> r(b);
    if (!r.load(std::memory_order_relaxed)) r.store(true, std::memory_order_relaxed);
}

// A module's names: what it declares, and what it imports (D73).
struct Scope {
    Module* module = nullptr;
    bool has_generated_imports = false;
    std::unordered_map<Name, Item*> items;
    struct Import {
        Item* item;
        Span span;
        bool used = false;
        // Written by an attribute, whose imports can name an item the module imports too.
        bool generated = false;
    };
    std::unordered_map<Name, Import> imports;
    // `import std.fs`: `fs` names the module, and `fs.read` its item `read` (CLX-138).
    struct ModuleImport {
        Module* module;
        Span span;
        bool used = false;
        bool generated = false;
    };
    std::unordered_map<Name, ModuleImport> modules;
    // Names an import couldn't bring in, which has said why, so their uses say nothing more
    // (CLX-207).
    std::unordered_set<Name> failed;
};

struct Qualified {
    Name alias;
    Name member;
};

struct ImplInfo {
    Item* impl = nullptr;
    Type* self = nullptr;   // the type it's for, which can mention the impl's parameters
    Item* iface = nullptr;  // null for an impl without an interface
    std::unordered_map<Name, Item*> members;
    std::unordered_map<Name, Item*> types;  // its associated types, `type Item = i32` (CLX-72)
    bool used = false;
};

struct DeferredBounds {
    Slice<Type*> params;
    std::vector<Type*> args;
    Span span;
    std::string what;
};

struct AttributeUse {
    Item* item;
    const Attribute* attr;
};

struct FieldAttribute {
    Item* item;  // the struct or enum the field is in
    const Attribute* attr;
};

struct ItemTypesHash {
    std::size_t operator()(const std::pair<Item*, std::vector<Type*>>& k) const noexcept {
        std::size_t h = std::hash<Item*>{}(k.first);
        for (Type* t : k.second) h ^= std::hash<Type*>{}(t) + 0x9e3779b97f4a7c15ULL + (h << 6) + (h >> 2);
        return h;
    }
};

struct HandKeyHash {
    std::size_t operator()(const std::pair<const Type*, int>& k) const noexcept {
        std::size_t h = std::hash<const Type*>{}(k.first);
        return h ^ (static_cast<std::size_t>(k.second) + 0x9e3779b97f4a7c15ULL + (h << 6) + (h >> 2));
    }
};

struct ProjKeyHash {
    std::size_t operator()(const std::tuple<Type*, Item*, Item*>& k) const noexcept {
        std::size_t h = std::hash<Type*>{}(std::get<0>(k));
        h ^= std::hash<Item*>{}(std::get<1>(k)) + 0x9e3779b97f4a7c15ULL + (h << 6) + (h >> 2);
        h ^= std::hash<Item*>{}(std::get<2>(k)) + 0x9e3779b97f4a7c15ULL + (h << 6) + (h >> 2);
        return h;
    }
};

struct SharedCheck {
    static constexpr int kOperators = 6;

    CheckContext ctx;
    Program& prog;

    bool incremental = false;
    IncrementalCheck* incr = nullptr;
    std::unordered_set<Item*> unchecked_stub_generics;
    bool parallel = false;
    Arena shared_arena;
    Arena fn_inst_arena;
    std::recursive_mutex type_inst_mu;
    std::mutex fn_inst_mu;
    std::mutex hand_mu;
    std::vector<Type*> wave_new_types;
    std::vector<Item*> wave_new_fns;
    std::unordered_map<Item*, std::size_t> fn_inst_caller;
    std::unordered_map<const Module*, std::uint32_t> module_index;

    // Shared immutable-after-decls & locked tables.
    Scope* core_scope = nullptr;
    Item* prop_iface[kProps] = {};
    Type* hasher_type = nullptr;
    bool hand_ready = false;
    std::unordered_map<std::pair<const Type*, int>, Item*, HandKeyHash> hand;
    Name n_Hasher{}, n_add{}, n_From{}, n_Error{}, n_Caller{}, n_context{}, n_Iterator{}, n_next{};
    Item* from_iface = nullptr;
    Item* iterator_iface = nullptr;
    Item* index_iface = nullptr;
    Item* set_index_iface = nullptr;
    Name n_Index{}, n_SetIndex{}, n_index{}, n_set_index{};
    Name n_op_iface[kOperators] = {};
    Name n_op_fn[kOperators] = {};
    Item* op_iface[kOperators] = {};
    Item* error_item = nullptr;
    Item* error_from_fn = nullptr;
    Item* error_context_fn = nullptr;
    Item* error_add_fn = nullptr;
    Item* pool_item = nullptr;
    Item* task_iface = nullptr;
    std::unordered_map<std::pair<Item*, std::vector<Type*>>, Item*, ItemTypesHash> iface_instances;
    Name n_JavaHashMap{}, n_JavaHashSet{}, n_OpenHashMap{}, n_OpenHashSet{}, n_LinkedMap{}, n_LinkedSet{}, n_JavaHash{}, n_java_hash{}, n_Send{};
    Name n_Box{}, n_Shared{}, n_value{};
    Name n_Deque{}, n_SlotMap{}, n_Handle{}, n_PriorityQueue{}, n_SortedMap{}, n_SortedSet{}, n_Arena{}, n_ArenaList{};
    Name n_Sender{}, n_Receiver{}, n_Thread{}, n_Task{}, n_Pool{}, n_run{}, n_Library{};
    Name n_self{}, n_underscore{}, n_Self{}, n_List{}, n_Map{}, n_Set{}, n_Copy{}, n_Equal{}, n_Display{}, n_Hash{}, n_Order{},
        n_Ordering{}, n_copy{}, n_cmp{}, n_ok{}, n_err{}, n_closure{};
    Item* result_item = nullptr;
    Item* ordering_item = nullptr;
    std::atomic<bool> ordering_used{false};
    std::vector<Name> builtin_names, reserved_names;
    std::unordered_set<Name> builtin_name_set;
    std::unordered_map<Name, Type*> prim_by_name;
    std::unordered_map<const Module*, std::unique_ptr<Scope>> scopes;
    std::unordered_map<Name, Qualified> qualified;
    std::vector<Item*> structs, enums, consts, impls, all_fns, externs;
    std::vector<AttributeUse> attribute_uses;
    std::vector<FieldAttribute> field_attributes;
    std::unordered_map<const Item*, std::vector<std::string_view>> attribute_reads;
    std::unordered_map<std::string_view, Item*> c_functions;
    std::unordered_map<std::string_view, Item*> export_c_names;
    std::unordered_map<Item*, bool> checking_consts;
    std::vector<Item*> aliases;
    std::vector<Item*> interfaces;
    std::vector<std::unique_ptr<ImplInfo>> impl_infos;
    std::unordered_map<const void*, std::vector<ImplInfo*>> impls_by_head;
    std::vector<std::pair<Type*, GenericParam*>> param_decls;
    std::unordered_map<Type*, Name> param_names;
    std::unordered_map<Type*, Span> param_spans;
    std::unordered_map<Type*, Item*> param_owner;
    std::unordered_map<Type*, std::uint8_t> param_used;
    std::unordered_map<std::pair<Item*, std::vector<Type*>>, Type*, ItemTypesHash> type_instances;
    std::unordered_map<std::pair<Item*, std::vector<Type*>>, Item*, ItemTypesHash> fn_instances;
    std::vector<Type*> instances;
    std::unordered_map<Item*, std::vector<Type*>> unfilled;
    std::vector<Item*> pending_fns;
    std::vector<DeferredBounds> deferred_bounds;
    std::vector<std::tuple<const Type*, Span, TableKind>> deferred_keys;
    std::unordered_set<std::string> c_names;
    std::unordered_set<std::string> prefixes;
    std::unordered_set<Item*> failed_generics;
    std::unordered_set<const Item*> deep_reported;
    std::vector<Item*> closure_items;
    std::vector<std::pair<Item*, bool>> closure_moves;
    std::vector<Type*> pending_defaults;
    bool defaults_ready = false;
    bool defer_bounds = false;
    Target target = kHost;
    std::unordered_map<std::tuple<Type*, Item*, Item*>, Type*, ProjKeyHash> projections;
    CheckOptions check_opt;
    std::atomic<bool> uses_unsafe{false};

    SharedCheck(CheckContext c, Program& p) : ctx(c), prog(p) {}
};

class Checker {
public:
    Checker(SharedCheck& s, CheckContext ctx, bool init_names)
        : S_(s),
          ctx_(ctx),
          T(ctx.types),
          prog_(s.prog),
          core_scope_(s.core_scope),
          prop_iface_(s.prop_iface),
          hasher_type_(s.hasher_type),
          hand_ready_(s.hand_ready),
          hand_(s.hand),
          n_Hasher_(s.n_Hasher), n_add_(s.n_add), n_From_(s.n_From), n_Error_(s.n_Error),
          n_Caller_(s.n_Caller), n_context_(s.n_context), n_Iterator_(s.n_Iterator), n_next_(s.n_next),
          from_iface_(s.from_iface), iterator_iface_(s.iterator_iface), index_iface_(s.index_iface),
          set_index_iface_(s.set_index_iface),
          n_Index_(s.n_Index), n_SetIndex_(s.n_SetIndex), n_index_(s.n_index), n_set_index_(s.n_set_index),
          n_op_iface_(s.n_op_iface), n_op_fn_(s.n_op_fn), op_iface_(s.op_iface),
          error_item_(s.error_item), error_from_fn_(s.error_from_fn), error_context_fn_(s.error_context_fn),
          error_add_fn_(s.error_add_fn),
          iface_instances_(s.iface_instances),
          n_JavaHashMap_(s.n_JavaHashMap), n_JavaHashSet_(s.n_JavaHashSet), n_OpenHashMap_(s.n_OpenHashMap),
          n_OpenHashSet_(s.n_OpenHashSet), n_LinkedMap_(s.n_LinkedMap), n_LinkedSet_(s.n_LinkedSet),
          n_JavaHash_(s.n_JavaHash), n_java_hash_(s.n_java_hash), n_Send_(s.n_Send),
          n_Box_(s.n_Box), n_Shared_(s.n_Shared), n_value_(s.n_value),
          n_Deque_(s.n_Deque), n_SlotMap_(s.n_SlotMap), n_Handle_(s.n_Handle), n_PriorityQueue_(s.n_PriorityQueue),
          n_SortedMap_(s.n_SortedMap), n_SortedSet_(s.n_SortedSet), n_Arena_(s.n_Arena), n_ArenaList_(s.n_ArenaList),
          n_Sender_(s.n_Sender), n_Receiver_(s.n_Receiver), n_Thread_(s.n_Thread), n_Task_(s.n_Task),
          n_Pool_(s.n_Pool), n_run_(s.n_run), n_Library_(s.n_Library),
          n_self_(s.n_self), n_underscore_(s.n_underscore), n_Self_(s.n_Self), n_List_(s.n_List),
          n_Map_(s.n_Map), n_Set_(s.n_Set), n_Copy_(s.n_Copy), n_Equal_(s.n_Equal), n_Display_(s.n_Display),
          n_Hash_(s.n_Hash), n_Order_(s.n_Order), n_Ordering_(s.n_Ordering), n_copy_(s.n_copy),
          n_cmp_(s.n_cmp), n_ok_(s.n_ok), n_err_(s.n_err), n_closure_(s.n_closure),
          result_item_(s.result_item), ordering_item_(s.ordering_item),
          builtin_names_(s.builtin_names), reserved_names_(s.reserved_names),
          builtin_name_set_(s.builtin_name_set), prim_by_name_(s.prim_by_name),
          scopes_(s.scopes), qualified_(s.qualified),
          structs_(s.structs), enums_(s.enums), consts_(s.consts), impls_(s.impls), all_fns_(s.all_fns), externs_(s.externs),
          attribute_uses_(s.attribute_uses), field_attributes_(s.field_attributes), attribute_reads_(s.attribute_reads),
          c_functions_(s.c_functions), export_c_names_(s.export_c_names),
          checking_consts_(s.checking_consts), aliases_(s.aliases), interfaces_(s.interfaces),
          impl_infos_(s.impl_infos), impls_by_head_(s.impls_by_head),
          param_decls_(s.param_decls), param_names_(s.param_names), param_spans_(s.param_spans),
          param_owner_(s.param_owner), param_used_(s.param_used),
          type_instances_(s.type_instances), fn_instances_(s.fn_instances), instances_(s.instances),
          unfilled_(s.unfilled), pending_fns_(s.pending_fns),
          deferred_bounds_(s.deferred_bounds), deferred_keys_(s.deferred_keys),
          c_names_(s.c_names), prefixes_(s.prefixes), failed_generics_(s.failed_generics),
          deep_reported_(s.deep_reported),
          closure_items_(s.closure_items), closure_moves_(s.closure_moves),
          pending_defaults_(s.pending_defaults), defaults_ready_(s.defaults_ready),
          defer_bounds_(s.defer_bounds), projections_(s.projections) {
        if (!init_names) return;
        n_closure_ = ctx.names.intern("closure");
        n_self_ = ctx.names.intern("self");
        n_underscore_ = ctx.names.intern("_");
        n_Self_ = ctx.names.intern("Self");
        for (const char* b : {"print", "println", "eprint", "eprintln", "panic", "assert"}) {
            Name n = ctx.names.intern(b);
            builtin_names_.push_back(n);
            builtin_name_set_.insert(n);
        }
        for (const char* b : {"some", "ok", "err", "List", "Box", "Shared", "Deque", "SlotMap", "Handle", "PriorityQueue", "Arena", "ArenaList", "Map", "Set", "JavaHashMap", "JavaHashSet", "OpenHashMap", "OpenHashSet", "LinkedMap", "LinkedSet", "SortedMap", "SortedSet", "Copy", "Send", "Sender", "Receiver", "Thread",
                              "Library", "Equal", "Display",
                              "Hash", "Order", "Ordering", "Hasher", "From", "JavaHash", "Iterator", "Add", "Sub", "Mul", "Div", "Rem",
                              "Neg"}) {
            Name n = ctx.names.intern(b);
            reserved_names_.push_back(n);
            builtin_name_set_.insert(n);
        }
        for (const char* p : {"i8", "i16", "i32", "i64", "u8", "u16", "u32", "u64", "usize", "f32", "f64", "bool", "char", "rune", "str", "String",
                              "f32x4", "f32x8", "f64x2", "f64x4", "i32x4", "i32x8", "u32x4", "u32x8",
                              "i64x2", "i64x4", "u64x2", "u64x4", "i16x8", "i16x16", "u16x8", "u16x16",
                              "i8x16", "i8x32", "u8x16", "u8x32"}) {
            Name n = ctx.names.intern(p);
            builtin_name_set_.insert(n);
            prim_by_name_.emplace(n, T.primitive(p));
        }
        {
            const char* ifaces[kOperators] = {"Add", "Sub", "Mul", "Div", "Rem", "Neg"};
            const char* fns[kOperators] = {"add", "sub", "mul", "div", "rem", "neg"};
            for (int k = 0; k < kOperators; k++) {
                n_op_iface_[k] = ctx.names.intern(ifaces[k]);
                n_op_fn_[k] = ctx.names.intern(fns[k]);
            }
        }
        n_List_ = ctx.names.intern("List");
        n_Deque_ = ctx.names.intern("Deque");
        n_SlotMap_ = ctx.names.intern("SlotMap");
        n_Handle_ = ctx.names.intern("Handle");
        n_PriorityQueue_ = ctx.names.intern("PriorityQueue");
        n_Box_ = ctx.names.intern("Box");
        n_Shared_ = ctx.names.intern("Shared");
        n_value_ = ctx.names.intern("value");
        n_Arena_ = ctx.names.intern("Arena");
        n_ArenaList_ = ctx.names.intern("ArenaList");
        n_Sender_ = ctx.names.intern("Sender");
        n_Receiver_ = ctx.names.intern("Receiver");
        n_Thread_ = ctx.names.intern("Thread");
        n_Library_ = ctx.names.intern("Library");
        n_Task_ = ctx.names.intern("Task");
        n_Pool_ = ctx.names.intern("Pool");
        n_run_ = ctx.names.intern("run");
        n_SortedMap_ = ctx.names.intern("SortedMap");
        n_SortedSet_ = ctx.names.intern("SortedSet");
        n_Map_ = ctx.names.intern("Map");
        n_Set_ = ctx.names.intern("Set");
        n_JavaHashMap_ = ctx.names.intern("JavaHashMap");
        n_JavaHashSet_ = ctx.names.intern("JavaHashSet");
        n_OpenHashMap_ = ctx.names.intern("OpenHashMap");
        n_OpenHashSet_ = ctx.names.intern("OpenHashSet");
        n_LinkedMap_ = ctx.names.intern("LinkedMap");
        n_LinkedSet_ = ctx.names.intern("LinkedSet");
        n_JavaHash_ = ctx.names.intern("JavaHash");
        n_Iterator_ = ctx.names.intern("Iterator");
        n_Index_ = ctx.names.intern("Index");
        n_SetIndex_ = ctx.names.intern("SetIndex");
        n_index_ = ctx.names.intern("index");
        n_set_index_ = ctx.names.intern("set_index");
        n_next_ = ctx.names.intern("next");
        n_Send_ = ctx.names.intern("Send");
        n_java_hash_ = ctx.names.intern("java_hash");
        n_Hash_ = ctx.names.intern("Hash");
        n_Order_ = ctx.names.intern("Order");
        n_Ordering_ = ctx.names.intern("Ordering");
        n_cmp_ = ctx.names.intern("cmp");
        n_Copy_ = ctx.names.intern("Copy");
        n_Equal_ = ctx.names.intern("Equal");
        n_Display_ = ctx.names.intern("Display");
        n_copy_ = ctx.names.intern("copy");
        n_Hasher_ = ctx.names.intern("Hasher");
        n_add_ = ctx.names.intern("add");
        n_From_ = ctx.names.intern("From");
        n_Error_ = ctx.names.intern("Error");
        n_Caller_ = ctx.names.intern("Caller");
        n_context_ = ctx.names.intern("context");
        n_ok_ = ctx.names.intern("ok");
        n_err_ = ctx.names.intern("err");
    }

    void run(const std::vector<Module*>& modules, const CheckOptions& opt, IncrementalCheck* incr = nullptr) {
        S_.check_opt = opt;
        S_.uses_unsafe.store(false, std::memory_order_relaxed);
        S_.incr = incr;
        S_.incremental = incr && incr->incremental;
        S_.target = opt.target;
        bool need_main = opt.need_main;
        bool library = opt.library;
        bool c_library = opt.c_library;
        bool detail = std::getenv("CALX_TIMINGS_DETAIL") != nullptr;
        auto now = [] { return std::chrono::steady_clock::now(); };
        auto since = [](auto t) { return std::chrono::duration<double, std::milli>(std::chrono::steady_clock::now() - t).count(); };
        unsigned max_threads = job_count();
        if (std::size_t n = jobs_in("CALX_CHECK_THREADS")) max_threads = static_cast<unsigned>(std::min<std::size_t>(max_threads, n));
        auto tc0 = now();
        prog_.modules = modules;
        std::size_t total_items = 0;
        for (std::size_t i = 0; i < modules.size(); i++) {
            S_.module_index.emplace(modules[i], static_cast<std::uint32_t>(i));
            total_items += modules[i]->items.size();
        }
        c_names_.reserve(total_items * 2 + 256);
        for (Module* m : modules) {
            auto scope = std::make_unique<Scope>();
            scope->module = m;
            scope_ = scope.get();
            scopes_.emplace(m, std::move(scope));
            set_prefix(m);
            collect(m);
        }
        for (Module* m : modules) {
            if (m->builtin) {
                find_core(m);
            } else {
                std::string mn = module_name(m);
                if (mn == "std.panic") {
                    find_panic(m);
                } else if (mn == "std.plugin") {
                    find_plugin(m);
                } else if (mn == "std.memory") {
                    find_memory(m);
                } else if (mn == "std.pool") {
                    auto& items = scopes_.at(m)->items;
                    if (auto it = items.find(n_Pool_); it != items.end() && it->second->kind == ItemKind::struct_) {
                        S_.pool_item = it->second;
                    }
                } else if (mn == "std.thread") {
                    auto& items = scopes_.at(m)->items;
                    if (auto it = items.find(n_Task_); it != items.end() && it->second->kind == ItemKind::interface) {
                        S_.task_iface = it->second;
                    }
                }
            }
        }
        std::vector<Module*> to_qualify;
        for (Module* m : modules) {
            resolve_imports(m);
            if (!scopes_.at(m)->modules.empty()) to_qualify.push_back(m);
        }
        if (max_threads > 1 && to_qualify.size() >= 8) {
            unsigned nt = std::min(max_threads, static_cast<unsigned>(to_qualify.size() / 2));
            if (nt < 1) nt = 1;
            struct QualWorker {
                Arena arena;
                std::unordered_map<Name, Qualified> qualified;
                std::vector<std::pair<std::size_t, std::unique_ptr<Diagnostics>>> diags;
            };
            std::vector<QualWorker> workers(nt);
            std::atomic<std::size_t> next{0};
            ctx_.names.set_parallel(true);
            worker_pool_.run(nt, [&](unsigned w) {
                QualWorker& wk = workers[w];
                for (;;) {
                    std::size_t idx = next.fetch_add(1, std::memory_order_relaxed);
                    if (idx >= to_qualify.size()) break;
                    Diagnostics d(ctx_.sources);
                    CheckContext wctx{ctx_.sources, ctx_.names, wk.arena, d, T};
                    Checker wc(S_, wctx, false);
                    wc.local_qualified_ = &wk.qualified;
                    wc.qualify_module(to_qualify[idx]);
                    if (!d.all().empty()) wk.diags.emplace_back(idx, std::make_unique<Diagnostics>(std::move(d)));
                }
            });
            ctx_.names.set_parallel(false);
            std::vector<std::pair<std::size_t, std::unique_ptr<Diagnostics>>> all_d;
            for (QualWorker& wk : workers) {
                ctx_.arena.adopt(std::move(wk.arena));
                for (auto& [k, v] : wk.qualified) qualified_.emplace(k, v);
                for (auto& p : wk.diags) all_d.push_back(std::move(p));
            }
            std::sort(all_d.begin(), all_d.end(), [](const auto& a, const auto& b) { return a.first < b.first; });
            for (auto& p : all_d) ctx_.diags.adopt(std::move(*p.second));
        } else {
            for (Module* m : to_qualify) qualify_module(m);
        }
        double t_collect = since(tc0);
        auto tc1 = now();
        // Bounds are checked once every impl is known, since a type's fields can need one, and so
        // can a bound's own arguments, as in `T: From<Wrapper<U>>`.
        defer_bounds_ = true;
        resolve_params();
        for (Item* it : aliases_) resolve_alias(it);
        for (Item* it : interfaces_) resolve_assoc_decls(it);
        // Each impl's type and interface before any field or signature, which can name a type's
        // associated types, then its members once the interfaces' are known (CLX-72).
        std::vector<ImplInfo*> collected;
        for (Item* it : impls_) {
            if (ImplInfo* info = collect_impl(it)) collected.push_back(info);
        }
        for (Item* it : structs_) resolve_fields(it);
        for (Item* it : enums_) resolve_enum(it);
        for (Item* it : interfaces_) collect_interface(it);
        for (ImplInfo* info : collected) collect_impl_members(info);
        check_one_name();
        // What was worked out about the derived properties before every impl was known could be
        // wrong for a type that writes its own.
        for (Derived& d : derived_) {
            d.known.clear();
            d.order.clear();
        }
        hand_ready_ = true;
        check_hand_written();
        defer_bounds_ = false;
        for (const DeferredBounds& d : deferred_bounds_) check_bounds(d.params, d.args, d.span, d.what);
        for (const auto& [key, span, table] : deferred_keys_) check_key(key, span, table);
        // Defaults come after the enums, since a default can be a variant, whose tag the enum sets.
        for (Item* it : structs_) check_defaults(it);
        defaults_ready_ = true;
        for (std::size_t i = 0; i < pending_defaults_.size(); i++) check_instance_defaults(pending_defaults_[i]);
        pending_defaults_.clear();
        for (Item* f : all_fns_) check_signature(f);
        collect_exports();
        collect_c_exports();
        collect_c_structs();
        collect_on_load();
        collect_drops();
        collect_tests();
        for (Item* f : all_fns_) {
            if (f->is_attribute) check_attribute_fn(f);
        }
        check_attribute_uses();
        for (Item* f : externs_) check_extern(f);
        for (Item* c : consts_) check_const(c);
        // Freeze built-in helper items before any parallel checking phase.
        (void)result_item();
        (void)ordering_item(false);
        std::size_t decls_instances_n = instances_.size();
        std::size_t decls_compounds_n = T.compounds().size();
        std::size_t decls_fns_n = T.fn_types().size();
        double t_decls = since(tc1);

        // Schedule-independent canonical ordering for items and types (never compares raw pointers).
        auto item_cmp = [&](const Item* a, const Item* b) -> int {
            if (a == b) return 0;
            if (!a) return -1;
            if (!b) return 1;
            std::int64_t ma = a->module ? static_cast<std::int64_t>(S_.module_index.at(a->module)) : -1;
            std::int64_t mb = b->module ? static_cast<std::int64_t>(S_.module_index.at(b->module)) : -1;
            if (ma != mb) return ma < mb ? -1 : 1;
            if (a->name_span.file != b->name_span.file) return a->name_span.file < b->name_span.file ? -1 : 1;
            if (a->name_span.begin != b->name_span.begin) return a->name_span.begin < b->name_span.begin ? -1 : 1;
            if (a->span.begin != b->span.begin) return a->span.begin < b->span.begin ? -1 : 1;
            std::string_view na = a->name ? text(a->name) : std::string_view{};
            std::string_view nb = b->name ? text(b->name) : std::string_view{};
            if (na != nb) return na < nb ? -1 : 1;
            if (a->c_name != b->c_name) return a->c_name < b->c_name ? -1 : 1;
            return 0;
        };
        auto type_cmp = [&](auto& self, const Type* a, const Type* b) -> int {
            if (a == b) return 0;
            if (!a) return -1;
            if (!b) return 1;
            if (a->kind != b->kind) return static_cast<int>(a->kind) < static_cast<int>(b->kind) ? -1 : 1;
            switch (a->kind) {
                case TypeKind::int_:
                case TypeKind::float_:
                    if (a->bits != b->bits) return a->bits < b->bits ? -1 : 1;
                    if (a->is_signed != b->is_signed) return a->is_signed < b->is_signed ? -1 : 1;
                    if (a->is_usize != b->is_usize) return a->is_usize < b->is_usize ? -1 : 1;
                    return 0;
                case TypeKind::simd:
                    if (a->length != b->length) return a->length < b->length ? -1 : 1;
                    return self(self, a->elem, b->elem);
                case TypeKind::struct_:
                case TypeKind::enum_: {
                    bool ga = a->generic != nullptr, gb = b->generic != nullptr;
                    if (ga != gb) return ga < gb ? -1 : 1;
                    if (!ga) return item_cmp(a->item, b->item);
                    if (int c = item_cmp(a->generic, b->generic)) return c;
                    if (a->args.size() != b->args.size()) return a->args.size() < b->args.size() ? -1 : 1;
                    for (std::size_t i = 0; i < a->args.size(); i++) {
                        if (int c = self(self, a->args[i], b->args[i])) return c;
                    }
                    return 0;
                }
                case TypeKind::list:
                    if (a->heap != b->heap) return a->heap < b->heap ? -1 : 1;
                    if (a->shared != b->shared) return a->shared < b->shared ? -1 : 1;
                    if (a->boxed != b->boxed) return a->boxed < b->boxed ? -1 : 1;
                    if (a->arena_list != b->arena_list) return a->arena_list < b->arena_list ? -1 : 1;
                    return self(self, a->elem, b->elem);
                case TypeKind::optional:
                case TypeKind::deque:
                case TypeKind::slot_map:
                case TypeKind::handle:
                case TypeKind::sender:
                case TypeKind::receiver:
                    return self(self, a->elem, b->elem);
                case TypeKind::array:
                    if (bool(a->size) != bool(b->size)) return bool(a->size) < bool(b->size) ? -1 : 1;
                    if (a->size) {
                        if (int c = self(self, a->size, b->size)) return c;
                    } else if (a->length != b->length) {
                        return a->length < b->length ? -1 : 1;
                    }
                    return self(self, a->elem, b->elem);
                case TypeKind::length:
                    return a->length < b->length ? -1 : (a->length > b->length ? 1 : 0);
                case TypeKind::map:
                    if (a->table != b->table) return static_cast<int>(a->table) < static_cast<int>(b->table) ? -1 : 1;
                    if (int c = self(self, a->key, b->key)) return c;
                    return self(self, a->elem, b->elem);
                case TypeKind::set:
                    if (a->table != b->table) return static_cast<int>(a->table) < static_cast<int>(b->table) ? -1 : 1;
                    return self(self, a->elem, b->elem);
                case TypeKind::pointer:
                    if (a->is_const != b->is_const) return a->is_const < b->is_const ? -1 : 1;
                    return self(self, a->elem, b->elem);
                case TypeKind::tuple:
                    if (a->elems.size() != b->elems.size()) return a->elems.size() < b->elems.size() ? -1 : 1;
                    for (std::size_t i = 0; i < a->elems.size(); i++) {
                        if (int c = self(self, a->elems[i], b->elems[i])) return c;
                    }
                    return 0;
                case TypeKind::fn_:
                    if (a->unsafe_fn != b->unsafe_fn) return a->unsafe_fn < b->unsafe_fn ? -1 : 1;
                    if (a->c_abi != b->c_abi) return a->c_abi < b->c_abi ? -1 : 1;
                    if (a->elems.size() != b->elems.size()) return a->elems.size() < b->elems.size() ? -1 : 1;
                    for (std::size_t i = 0; i < a->modes.size(); i++) {
                        if (a->modes[i] != b->modes[i]) return a->modes[i] < b->modes[i] ? -1 : 1;
                    }
                    if (int c = self(self, a->elem, b->elem)) return c;
                    for (std::size_t i = 0; i < a->elems.size(); i++) {
                        if (int c = self(self, a->elems[i], b->elems[i])) return c;
                    }
                    return 0;
                case TypeKind::dyn: {
                    const Item* ra = iface_root(a->item);
                    const Item* rb = iface_root(b->item);
                    if (int c = item_cmp(ra, rb)) return c;
                    if (a->item->type_args.size() != b->item->type_args.size()) {
                        return a->item->type_args.size() < b->item->type_args.size() ? -1 : 1;
                    }
                    for (std::size_t i = 0; i < a->item->type_args.size(); i++) {
                        if (int c = self(self, a->item->type_args[i], b->item->type_args[i])) return c;
                    }
                    return 0;
                }
                case TypeKind::closure:
                    return a->item->c_name < b->item->c_name ? -1 : (a->item->c_name > b->item->c_name ? 1 : 0);
                case TypeKind::param:
                    if (a->name != b->name) return a->name < b->name ? -1 : 1;
                    if (a->length_param != b->length_param) return a->length_param < b->length_param ? -1 : 1;
                    if (bool(a->assoc_base) != bool(b->assoc_base)) return bool(a->assoc_base) < bool(b->assoc_base) ? -1 : 1;
                    if (a->assoc_base) return self(self, a->assoc_base, b->assoc_base);
                    return 0;
                default:
                    return 0;
            }
        };
        auto type_less = [&](const Type* a, const Type* b) { return type_cmp(type_cmp, a, b) < 0; };
        auto fn_inst_less = [&](const Item* a, const Item* b) {
            if (int c = item_cmp(a->origin, b->origin)) return c < 0;
            if (a->type_args.size() != b->type_args.size()) return a->type_args.size() < b->type_args.size();
            for (std::size_t i = 0; i < a->type_args.size(); i++) {
                if (int c = type_cmp(type_cmp, a->type_args[i], b->type_args[i])) return c < 0;
            }
            return false;
        };

        auto flush_wave = [&]() {
            ctx_.arena.adopt(std::move(S_.shared_arena));
            ctx_.arena.adopt(std::move(S_.fn_inst_arena));
            if (!S_.wave_new_types.empty()) {
                std::sort(S_.wave_new_types.begin(), S_.wave_new_types.end(), type_less);
                for (Type* t : S_.wave_new_types) t->item->c_name = type_instance_c_name(t);
                S_.wave_new_types.clear();
            }
            if (!S_.wave_new_fns.empty()) {
                std::sort(S_.wave_new_fns.begin(), S_.wave_new_fns.end(), fn_inst_less);
                for (Item* it : S_.wave_new_fns) {
                    it->c_name = fn_instance_c_name(it);
                    pending_fns_.push_back(it);
                }
                S_.wave_new_fns.clear();
            }
            S_.fn_inst_caller.clear();
            defaults_ready_ = true;
            for (std::size_t i = 0; i < pending_defaults_.size(); i++) check_instance_defaults(pending_defaults_[i]);
            pending_defaults_.clear();
        };

        auto run_parallel_batch = [&](const std::vector<Item*>& batch, bool is_inst, std::vector<unsigned char>* failed_flags) {
            unsigned nt = std::min(max_threads, static_cast<unsigned>(std::max<std::size_t>(1, batch.size() / (is_inst ? 2 : 32))));
            struct WorkerOut {
                Arena arena;
                std::vector<std::pair<std::size_t, std::unique_ptr<Diagnostics>>> diags;
                std::vector<std::pair<std::size_t, std::vector<Item*>>> closures_emit;
                std::vector<std::pair<std::size_t, std::vector<std::pair<Item*, bool>>>> closures_moves;
            };
            std::vector<WorkerOut> workers(nt);
            std::atomic<std::size_t> next{0};
            S_.parallel = true;
            defaults_ready_ = false;
            ctx_.names.set_parallel(true);
            T.set_parallel(true);
            worker_pool_.run(nt, [&](unsigned w) {
                WorkerOut& wk = workers[w];
                Diagnostics d(ctx_.sources);
                CheckContext wctx{ctx_.sources, ctx_.names, wk.arena, d, T};
                Checker wc(S_, wctx, false);
                wc.instance_mode_ = is_inst;
                const std::size_t kChunk = is_inst ? 2 : 16;
                for (;;) {
                    std::size_t lo = next.fetch_add(kChunk, std::memory_order_relaxed);
                    if (lo >= batch.size()) break;
                    std::size_t hi = std::min(lo + kChunk, batch.size());
                    for (std::size_t i = lo; i < hi; i++) {
                        Item* f = batch[i];
                        wc.current_fn_idx_ = i;
                        std::size_t before = d.error_count();
                        if (is_inst) f->body = wc.clone(f->origin->body);
                        wc.check_fn(f);
                        if (failed_flags && !f->type_params.empty() && d.error_count() != before) {
                            (*failed_flags)[i] = 1;
                        }
                        if (!d.all().empty()) {
                            auto saved = std::make_unique<Diagnostics>(std::move(d));
                            wk.diags.emplace_back(i, std::move(saved));
                            std::destroy_at(&d);
                            std::construct_at(&d, ctx_.sources);
                        }
                        if (!wc.local_closures_emit_.empty()) {
                            wk.closures_emit.emplace_back(i, std::move(wc.local_closures_emit_));
                            wc.local_closures_emit_.clear();
                        }
                        if (!wc.local_closures_moves_.empty()) {
                            wk.closures_moves.emplace_back(i, std::move(wc.local_closures_moves_));
                            wc.local_closures_moves_.clear();
                        }
                    }
                }
            });
            T.set_parallel(false);
            ctx_.names.set_parallel(false);
            S_.parallel = false;

            std::vector<std::pair<std::size_t, std::unique_ptr<Diagnostics>>> all_d;
            std::vector<std::pair<std::size_t, std::vector<Item*>>> all_ce;
            std::vector<std::pair<std::size_t, std::vector<std::pair<Item*, bool>>>> all_cm;
            for (WorkerOut& wk : workers) {
                ctx_.arena.adopt(std::move(wk.arena));
                for (auto& p : wk.diags) all_d.push_back(std::move(p));
                for (auto& p : wk.closures_emit) all_ce.push_back(std::move(p));
                for (auto& p : wk.closures_moves) all_cm.push_back(std::move(p));
            }
            std::sort(all_d.begin(), all_d.end(), [](const auto& a, const auto& b) { return a.first < b.first; });
            for (auto& p : all_d) ctx_.diags.adopt(std::move(*p.second));
            std::sort(all_ce.begin(), all_ce.end(), [](const auto& a, const auto& b) { return a.first < b.first; });
            for (auto& p : all_ce) {
                for (Item* c : p.second) {
                    c_names_.emplace(c->c_name);
                    closure_items_.push_back(c);
                }
            }
            std::sort(all_cm.begin(), all_cm.end(), [](const auto& a, const auto& b) { return a.first < b.first; });
            for (auto& p : all_cm) {
                for (auto& cm : p.second) {
                    c_names_.emplace(cm.first->c_name);
                    closure_moves_.push_back(cm);
                }
            }
            flush_wave();
        };

        auto tc2 = now();
        bool used_parallel = false;
        std::vector<Item*> fns_to_check;
        fns_to_check.reserve(all_fns_.size());
        if (S_.incremental) {
            for (Item* f : all_fns_) {
                if (f->body_skipped) continue;
                if (f->module->is_stub && !f->type_params.empty()) {
                    S_.unchecked_stub_generics.insert(f);
                    continue;
                }
                // `std.core` has no object of its own: a file that calls one of its few functions, such
                // as the one that shows an `Error`, has a copy unless a shared file does (CLX-636).
                if (f->module->is_stub && !f->module->builtin) continue;
                fns_to_check.push_back(f);
            }
        } else {
            fns_to_check = all_fns_;
        }
        if (fns_to_check.size() >= 128) {
            used_parallel = true;
            // Bytes, not `std::vector<bool>`: the checking threads set them at once, and bits in one word
            // are one memory location, so a write could undo another's.
            std::vector<unsigned char> failed_flags(fns_to_check.size(), 0);
            run_parallel_batch(fns_to_check, false, &failed_flags);
            for (std::size_t i = 0; i < fns_to_check.size(); i++) {
                if (failed_flags[i]) failed_generics_.insert(fns_to_check[i]);
                if (fns_to_check[i]->type_params.empty()) prog_.fns.push_back(fns_to_check[i]);
            }
        } else {
            for (Item* f : fns_to_check) {
                std::size_t before = ctx_.diags.error_count();
                check_fn(f);
                if (!f->type_params.empty() && ctx_.diags.error_count() != before) failed_generics_.insert(f);
            }
        }
        double t_fns = since(tc2);
        auto tc3 = now();
        // Each use of a generic function with real types makes an instance, checked here, which
        // can need more instances. A definition with errors has had them reported once, so its
        // instances aren't checked again.
        auto check_needed_stub_generics = [&](std::size_t from, std::size_t to) {
            if (S_.unchecked_stub_generics.empty()) return;
            std::vector<Item*> needed;
            for (std::size_t i = from; i < to; i++) {
                Item* orig = pending_fns_[i]->origin;
                if (orig && S_.unchecked_stub_generics.erase(orig)) needed.push_back(orig);
            }
            if (needed.empty()) return;
            instance_mode_ = false;
            for (Item* g : needed) {
                std::size_t before = ctx_.diags.error_count();
                check_fn(g);
                if (ctx_.diags.error_count() != before) failed_generics_.insert(g);
            }
            instance_mode_ = true;
        };
        instance_mode_ = true;
        make_drops(type_less);
        std::size_t wave_start = 0;
        while (wave_start < pending_fns_.size()) {
            std::size_t wave_end = pending_fns_.size();
            check_needed_stub_generics(wave_start, wave_end);
            std::vector<Item*> active;
            active.reserve(wave_end - wave_start);
            for (std::size_t i = wave_start; i < wave_end; i++) {
                Item* f = pending_fns_[i];
                if (failed_generics_.count(f->origin)) continue;
                // std.panic's `isolate` and the rest: the emitter writes their bodies (CLX-535), so only
                // the signature is checked, which can give back `()`.
                if (f->isolate) {
                    check_signature(f);
                    prog_.fns.push_back(f);
                    continue;
                }
                active.push_back(f);
            }
            if (active.size() >= 8) {
                used_parallel = true;
                run_parallel_batch(active, true, nullptr);
                for (Item* f : active) prog_.fns.push_back(f);
            } else {
                for (Item* f : active) {
                    // Copied now, after its definition was checked, so the copy keeps what that check
                    // worked out, such as which interface each call through a bound keeps to.
                    f->body = clone(f->origin->body);
                    check_fn(f);
                }
            }
            make_drops(type_less);
            wave_start = wave_end;
        }
        instance_mode_ = false;
        double t_inst = since(tc3);
        auto tc4 = now();
        for (Item* c : closure_items_) prog_.fns.push_back(c);
        if (used_parallel) {
            if (instances_.size() > decls_instances_n) {
                std::sort(instances_.begin() + static_cast<std::ptrdiff_t>(decls_instances_n), instances_.end(), type_less);
            }
            auto& comps = T.compounds_mut();
            if (comps.size() > decls_compounds_n) {
                std::sort(comps.begin() + static_cast<std::ptrdiff_t>(decls_compounds_n), comps.end(), type_less);
            }
            auto& fnts = T.fn_types_mut();
            if (fnts.size() > decls_fns_n) {
                std::sort(fnts.begin() + static_cast<std::ptrdiff_t>(decls_fns_n), fnts.end(), type_less);
            }
        }
        for (std::size_t i = 0; i < T.compounds().size(); i++) {
            Type* t = T.compounds()[i];
            if (t->kind == TypeKind::dyn && !t->open) dyn_signatures(t);
        }
        order_types();
        for (Type* t : T.compounds()) {
            if (t->table == TableKind::java && !t->open && orderable(t->kind == TypeKind::map ? t->key : t->elem)) {
                prog_.java_ordered.insert(t->kind == TypeKind::map ? t->key : t->elem);
            }
        }
        check_unused_items();
        check_required_uses();
        if (S_.incr && !S_.incr->capture_used_refs_for.empty() && ctx_.diags.error_count() == 0) {
            capture_used_refs();
        }
        double t_post = since(tc4);
        auto tc5 = now();
        // Ownership follows the types, so it waits for a program without type errors, as Rust's
        // borrow checker does. An instance's errors were its definition's (D76).
        if (ctx_.diags.error_count() == 0) {
            MoveContext mc{ctx_.names, ctx_.arena, ctx_.diags};
            std::vector<std::pair<Item*, bool>> fn_jobs;
            fn_jobs.reserve(fns_to_check.size() + pending_fns_.size());
            for (Item* f : fns_to_check) fn_jobs.emplace_back(f, true);
            for (Item* f : pending_fns_) {
                if (!f->isolate && !failed_generics_.count(f->origin)) fn_jobs.emplace_back(f, false);
            }
            check_moves_all(mc, fn_jobs, ctx_.sources);
            // A closure's, after the code around it's, whose locals it reads (CLX-98).
            check_moves_all(mc, closure_moves_, ctx_.sources);
        }
        double t_moves = since(tc5);
        if (detail) {
            std::fprintf(stderr, "  [check] collect: %.1f ms, decls: %.1f ms, fns: %.1f ms (%zu), inst: %.1f ms (%zu), post: %.1f ms, moves: %.1f ms\n",
                         t_collect, t_decls, t_fns, fns_to_check.size(), t_inst, pending_fns_.size(), t_post, t_moves);
        }
        prog_.uses_unsafe = S_.uses_unsafe.load(std::memory_order_relaxed);
        bool wasm = is_wasm(S_.target);
        find_main(modules.back(), need_main && !library && !c_library && !wasm);
        if (wasm) {
            check_wasm_restrictions(modules);
            if (need_main && !prog_.main && prog_.c_exports.empty()) {
                error(Span{modules.back()->file, 0, 0},
                      "a `wasm32` build needs `fn main()` or at least one function marked `@export_c`");
            }
        }
        if (c_library) {
            // CLX-334, CLX-390, CLX-620: a C-ABI library's code runs when its host calls what it exports to C,
            // or, CLX-736, as the system loads it, in its `@on_load` function.
            std::string kind = opt.c_library_kind ? opt.c_library_kind : "static library";
            if (prog_.on_load && opt.plugin) {
                error(prog_.on_load->name_span, "a plugin runs only when its host calls it, after `bind` and `calx_init()`, "
                                                "so it has no `@on_load`");
                prog_.on_load = nullptr;
            }
            if (prog_.main) {
                error(prog_.main->name_span, "a " + kind + " has no `main`: its host calls the functions it exports with "
                                             "`@export_c`");
            } else if (prog_.c_exports.empty() && !prog_.on_load) {
                error(Span{modules.back()->file, 0, 0},
                      "a " + kind + " exports at least one function to C: mark it `@export_c`" +
                          (opt.plugin ? "" : ", or mark the one it runs as it's loaded `@on_load`"));
            }
        } else if (prog_.on_load && (need_main || library || wasm || prog_.main)) {
            // `calx check` and `calx test` without `--staticlib` or `--cdylib` take a library's main
            // file too, as they take one without a `main`, so only a build that can't be one is told.
            error(prog_.on_load->name_span, std::string("`@on_load` runs as a static or shared library is loaded, so it's "
                                                        "for `--staticlib` and `--cdylib` builds") +
                                                (library ? "" : "; a program starts in `main`"));
            prog_.on_load = nullptr;
        }
        if (library) {
            // D123: a library's code runs when the program that opened it calls what it exports.
            if (prog_.main) {
                error(prog_.main->name_span, "a library has no `main`: the program that opens it has one, and calls what "
                                             "the library exports");
            } else if (prog_.exports.empty()) {
                error(Span{modules.back()->file, 0, 0}, "a library exports at least one function: mark it `@export`");
            }
        }
    }

private:
    // What each generic parameter stands for, in one use. Stored inline for up to 8 parameters
    // to avoid heap allocations on every method lookup and generic call.
    struct SmallSubst {
        using Pair = std::pair<Type*, Type*>;
        static constexpr std::size_t kInline = 8;
        Pair buf_[kInline];
        std::size_t n_;
        std::vector<Pair> extra_;

        SmallSubst() : n_(0) {}
        SmallSubst(std::initializer_list<Pair> init) : n_(0) {
            for (const Pair& p : init) emplace(p.first, p.second);
        }
        bool empty() const { return n_ == 0 && extra_.empty(); }
        std::size_t size() const { return extra_.empty() ? n_ : extra_.size(); }
        Pair* begin() { return extra_.empty() ? buf_ : extra_.data(); }
        Pair* end() { return begin() + size(); }
        const Pair* begin() const { return extra_.empty() ? buf_ : extra_.data(); }
        const Pair* end() const { return begin() + size(); }
        Pair* find(Type* k) {
            Pair* p = begin();
            Pair* e = p + size();
            for (; p != e; ++p) if (p->first == k) return p;
            return e;
        }
        const Pair* find(Type* k) const {
            const Pair* p = begin();
            const Pair* e = p + size();
            for (; p != e; ++p) if (p->first == k) return p;
            return e;
        }
        std::size_t count(Type* k) const { return find(k) != end() ? 1 : 0; }
        Type* at(Type* k) const { return find(k)->second; }
        std::pair<Pair*, bool> emplace(Type* k, Type* v) {
            if (Pair* it = find(k); it != end()) return {it, false};
            if (extra_.empty()) {
                if (n_ < kInline) {
                    buf_[n_] = {k, v};
                    return {&buf_[n_++], true};
                }
                extra_.assign(buf_, buf_ + n_);
            }
            extra_.emplace_back(k, v);
            return {&extra_.back(), true};
        }
        Type*& operator[](Type* k) {
            if (Pair* it = find(k); it != end()) return it->second;
            return emplace(k, nullptr).first->second;
        }
    };
    using Subst = SmallSubst;

    // The names an item binds, as parameters and in patterns, which `qualify_module` gathers
    // before it qualifies the item. Where a local may take the name of a module import (CLX-348),
    // `x.y` with `x` one of them is the local's `y`, not the module's. They're gathered only for
    // such items, and for the whole item rather than each block.
    std::unordered_set<Name> bound_here_;
    bool gathering_bound_ = false;

    // A generic parameter in scope: its name, the type it stands for, which is itself in a definition,
    // and the parameter.
    struct Given {
        Name first;
        Type* second;
        Type* param;
    };

    // Work on an item happens among its own module's names. Asked for from another module, say
    // to resolve an imported struct's fields in the middle of a function, it also sets aside that
    // function's locals and generic parameters, which mean nothing where the item is.
    class InModule {
    public:
        InModule(Checker& c, const Item* it) : c_(c) {
            if (!it || !it->module) return;
            Scope* s = c.scopes_.at(it->module).get();
            if (s == c.scope_) return;
            switched_ = true;
            scope_ = c.scope_;
            c.scope_ = s;
            env_.swap(c.env_);
            visible_.swap(c.visible_);
            marks_.swap(c.scope_marks_);
            loops_.swap(c.loops_);
            par_.swap(c.par_);
            closures_.swap(c.closures_);
            fn_ = c.fn_;
            item_ = c.current_item_;
            impl_ = c.current_impl_type_;
            c.fn_ = nullptr;
            c.current_item_ = nullptr;
            c.current_impl_type_ = nullptr;
        }
        ~InModule() {
            if (!switched_) return;
            c_.scope_ = scope_;
            c_.env_.swap(env_);
            c_.visible_.swap(visible_);
            c_.scope_marks_.swap(marks_);
            c_.loops_.swap(loops_);
            c_.par_.swap(par_);
            c_.closures_.swap(closures_);
            c_.fn_ = fn_;
            c_.current_item_ = item_;
            c_.current_impl_type_ = impl_;
        }
        InModule(const InModule&) = delete;
        InModule& operator=(const InModule&) = delete;

    private:
        Checker& c_;
        bool switched_ = false;
        Scope* scope_ = nullptr;
        std::vector<Given> env_;
        std::vector<Local*> visible_;
        std::vector<std::size_t> marks_;
        std::vector<LoopCtx> loops_;
        std::vector<ParLoop> par_;
        std::vector<ClosureCtx> closures_;
        Item* fn_ = nullptr;
        Item* item_ = nullptr;
        Type* impl_ = nullptr;
    };

    // The item `n` names in the module being worked on: one of its own, or one it imports.
    Item* find_item(Name n) {
        if (auto it = scope_->items.find(n); it != scope_->items.end()) return it->second;
        if (auto it = scope_->imports.find(n); it != scope_->imports.end()) {
            mark_used(it->second.used);
            return it->second.item;
        }
        // `std.core`'s names are reserved, so no module declares them, and every module sees them.
        if (core_scope_ && (n == n_Equal_ || n == n_Display_ || n == n_Hash_ || n == n_Order_ || n == n_Hasher_ || n == n_From_ ||
                            n == n_JavaHash_ || n == n_Iterator_ || operator_named(n) >= 0)) {
            if (auto it = core_scope_->items.find(n); it != core_scope_->items.end()) return it->second;
        }
        // `Error` isn't reserved: a module's own, or one it imports, comes first (CLX-95).
        if (core_scope_ && n == n_Error_) return error_item_;
        // Nor is `Caller`, what `caller()` gives (CLX-175).
        if (core_scope_ && n == n_Caller_) return core_scope_->items.at(n_Caller_);
        // Nor are `Index` and `SetIndex`, which `a[k]` calls on a type of one's own (CLX-72).
        if (core_scope_ && (n == n_Index_ || n == n_SetIndex_)) return core_scope_->items.at(n);
        return nullptr;
    }

    // `std.core`: the interfaces of the derived properties, and `Hasher` (D102), and `From`, which
    // `try` converts an error with (D103), and `JavaHash` (D105).
    void find_core(Module* m) {
        core_scope_ = scopes_.at(m).get();
        const Name names[] = {n_Equal_, n_Display_, n_Hash_, n_Order_, n_JavaHash_};
        for (int p = 0; p < kProps; p++) prop_iface_[p] = core_scope_->items.at(names[p]);
        Item* h = core_scope_->items.at(n_Hasher_);
        hasher_type_ = h->declared;
        prog_.hasher = hasher_type_;
        from_iface_ = core_scope_->items.at(n_From_);
        iterator_iface_ = core_scope_->items.at(n_Iterator_);
        index_iface_ = core_scope_->items.at(n_Index_);
        set_index_iface_ = core_scope_->items.at(n_SetIndex_);
        for (int k = 0; k < kOperators; k++) op_iface_[k] = core_scope_->items.at(n_op_iface_[k]);
        error_item_ = core_scope_->items.at(n_Error_);
        error_from_fn_ = core_scope_->items.at(ctx_.names.intern("error_from"));
        error_context_fn_ = core_scope_->items.at(ctx_.names.intern("error_context"));
        error_add_fn_ = core_scope_->items.at(ctx_.names.intern("error_add_context"));
        prog_.caller_from = core_scope_->items.at(ctx_.names.intern("caller_from"));
    }

    // `std.panic` (CLX-535): its `isolate`, `isolate_owned` and `isolate_unsafe`, whose instances
    // the emitter runs under a catch, and `caught`, which makes the error they give.
    void find_panic(Module* m) {
        Scope* scope = scopes_.at(m).get();
        const char* names[] = {"isolate", "isolate_owned", "isolate_unsafe"};
        for (std::uint8_t k = 0; k < 3; k++) {
            auto it = scope->items.find(ctx_.names.intern(names[k]));
            if (it != scope->items.end() && it->second->kind == ItemKind::fn) it->second->isolate = k + 1;
        }
        auto caught = scope->items.find(ctx_.names.intern("caught"));
        if (caught != scope->items.end() && caught->second->kind == ItemKind::fn) {
            caught->second->used = true;
            prog_.panic_caught = caught->second;
        }
        auto panic = scope->items.find(ctx_.names.intern("Panic"));
        if (panic != scope->items.end() && panic->second->kind == ItemKind::struct_) {
            bool has_trace = false, has_raw = false;
            for (std::uint32_t i = 0; i < panic->second->fields.size(); i++) {
                std::string_view fname = text(panic->second->fields[i].name);
                if (fname == "trace") {
                    prog_.panic_trace_field = i;
                    has_trace = true;
                } else if (fname == "raw_trace") {
                    prog_.panic_raw_field = i;
                    has_raw = true;
                }
            }
            if (has_trace && has_raw) prog_.panic_type = panic->second;
        }
    }

    // `std.plugin` (CLX-74): its `enter`, `enter_mut`, `enter_copy`, `enter_read` and `enter_slots`, whose
    // instances the emitter runs as a plugin's call, in the heap they're given, `stop_of`, which
    // makes the error they give, and the methods that take what the program gives a plugin,
    // `Heap.run`, `Slots.start`, `Slots.run`, `Instance.start`, `Instance.call` and `Instance.read`, checked
    // where they're called (`plugin_types_ok`).
    void find_plugin(Module* m) {
        Scope* scope = scopes_.at(m).get();
        const char* names[] = {"enter", "enter_mut", "enter_copy", "enter_read", "enter_slots"};
        for (std::uint8_t k = 0; k < std::size(names); k++) {
            auto it = scope->items.find(ctx_.names.intern(names[k]));
            if (it != scope->items.end() && it->second->kind == ItemKind::fn) it->second->isolate = k + 4;
        }
        auto stopped = scope->items.find(ctx_.names.intern("stop_of"));
        if (stopped != scope->items.end() && stopped->second->kind == ItemKind::fn) {
            stopped->second->used = true;
            prog_.plugin_stopped = stopped->second;
        }
        for (Item* it : m->items) {
            if (it->kind != ItemKind::impl) continue;
            for (Item* f : it->members) {
                std::string_view n = text(f->name);
                if (f->kind == ItemKind::fn && (n == "run" || n == "start" || n == "call" || n == "read")) f->plugin_entry = true;
            }
        }
    }

    // `std.memory` (CLX-738): `Global`'s `put` (9) and `take` (10), whose instances move a value in
    // and out of its type's cell, which the runtime keeps and locks.
    void find_memory(Module* m) {
        for (Item* it : m->items) {
            if (it->kind != ItemKind::impl || it->interface || !it->self_type || it->self_type->path.parts.size() != 1 ||
                text(it->self_type->path.parts[0]) != "Global") {
                continue;
            }
            for (Item* f : it->members) {
                if (f->kind != ItemKind::fn) continue;
                std::string_view n = text(f->name);
                if (n == "put") f->isolate = 9;
                else if (n == "take") f->isolate = 10;
            }
        }
    }

    // What in `t` a plugin's state or result can't hold, or null (CLX-74): memory or a count that
    // isn't in the plugin's heap, which its reset would leave behind or point into: a `Shared`, an
    // end of a queue, a thread, a library, a `dyn` value, an `Arena`, an `ArenaList`, a `@handle`
    // struct or a pointer. With `capture_only`, looks only for what a closure given to a plugin's
    // call can't read: `Shared`, `Sender`, `Receiver`, `dyn`, `Arena` and `ArenaList`, walking past
    // other kinds instead of stopping on them.
    const Type* plugin_escape(const Type* t, int depth, std::vector<const Item*>& seen, bool capture_only = false) {
        if (depth > 64) return nullptr;
        if (t->kind == TypeKind::struct_ || t->kind == TypeKind::enum_) {
            if (std::find(seen.begin(), seen.end(), t->item) != seen.end()) return nullptr;
            seen.push_back(t->item);
        }
        switch (t->kind) {
            case TypeKind::sender: case TypeKind::receiver: case TypeKind::dyn: case TypeKind::arena:
                return t;
            case TypeKind::pointer: case TypeKind::thread: case TypeKind::library:
                return capture_only ? nullptr : t;
            case TypeKind::list:
                if (t->shared || t->arena_list) return t;
                return plugin_escape(t->elem, depth + 1, seen, capture_only);
            case TypeKind::optional: case TypeKind::array: case TypeKind::deque: case TypeKind::set: case TypeKind::slot_map:
                return plugin_escape(t->elem, depth + 1, seen, capture_only);
            case TypeKind::map:
                if (const Type* h = plugin_escape(t->key, depth + 1, seen, capture_only)) return h;
                return plugin_escape(t->elem, depth + 1, seen, capture_only);
            case TypeKind::tuple:
                for (const Type* e : t->elems) {
                    if (const Type* h = plugin_escape(e, depth + 1, seen, capture_only)) return h;
                }
                return nullptr;
            case TypeKind::struct_: {
                if (!capture_only && t->item->is_handle) return t;
                for (const FieldDecl& f : t->item->fields) {
                    if (f.resolved) {
                        if (const Type* h = plugin_escape(f.resolved, depth + 1, seen, capture_only)) return h;
                    }
                }
                return nullptr;
            }
            case TypeKind::enum_:
                for (const VariantDecl& v : t->item->variants) {
                    for (const Type* x : v.types) {
                        if (const Type* h = plugin_escape(x, depth + 1, seen, capture_only)) return h;
                    }
                }
                return nullptr;
            default: return nullptr;
        }
    }

    // Checks a closure's captures (and any captured closures) against std.plugin's rules (CLX-74).
    // Caller holds `S_.type_inst_mu` when `S_.parallel`.
    bool plugin_captures_ok(Span at, const std::vector<Local*>& caps, std::vector<const Item*>& seen_cl) {
        for (Local* l : caps) {
            if (is_bad(l->type) || l->type->open) continue;
            if (l->type->kind == TypeKind::closure) {
                if (!plugin_closure_ok(l->type->item, seen_cl)) return false;
                continue;
            }
            std::vector<const Item*> seen;
            const Type* h = plugin_escape(l->type, 0, seen, true);
            if (!h) continue;
            error(at, "a closure given to a plugin's call can't read " + q(text(l->name)) + ", " +
                          (h == l->type ? a_type(h) : "which holds " + name_of(h)) +
                          (h->kind == TypeKind::dyn
                               ? ": what's behind a `dyn` value isn't known at compile time and could hold a `Shared`, "
                                 "a queue or an `Arena`; give the plugin what it needs as plain values"
                               : h->kind == TypeKind::arena
                                   ? ": lists made from an outer `Arena` inside the call would take chunks from the "
                                     "plugin's heap, which a reset would free; make an `Arena` inside the call, or give "
                                     "the plugin what it needs as plain values"
                                   : h->arena_list
                                       ? ": it holds a pointer to an outer `Arena`; copy it with `to_list()` first, or "
                                         "give the plugin what it needs as plain values"
                                       : ": a copy of it made inside would count an owner outside the plugin's heap, "
                                         "which a panic would never give back; give the plugin what it needs as plain "
                                         "values"));
            return false;
        }
        return true;
    }

    // Checks a closure passed to a plugin entry point, including through a generic helper.
    // Caller holds `S_.type_inst_mu` when `S_.parallel`.
    bool plugin_closure_ok(const Item* cl, std::vector<const Item*>& seen_cl) {
        if (!cl || cl->plugin_checked) return true;
        if (std::find(seen_cl.begin(), seen_cl.end(), cl) != seen_cl.end()) return true;
        seen_cl.push_back(cl);
        const_cast<Item*>(cl)->plugin_checked = true;
        if (cl->uses_unsafe) {
            error(cl->span, "a plugin's call can't use `unsafe`, whose pointers could keep memory its heap frees, or "
                            "change what's outside it and leave it half changed if the call panics");
            return false;
        }
        std::vector<Local*> caps(cl->captures.begin(), cl->captures.end());
        return plugin_captures_ok(cl->span, caps, seen_cl);
    }

    // Whether the types a call of std.plugin's `f` is given, `args`, can be a plugin's state or
    // result, and any closure among them obeys the plugin closure rules; reports the first that
    // can't at `at`.
    bool plugin_types_ok(const Item* f, const std::vector<Type*>& args, Span at) {
        std::unique_lock<std::recursive_mutex> lock(S_.type_inst_mu, std::defer_lock);
        if (S_.parallel) lock.lock();
        for (const Type* a : args) {
            if (a->kind == TypeKind::fn_) continue;
            if (a->kind == TypeKind::closure) {
                std::vector<const Item*> seen_cl;
                if (!plugin_closure_ok(a->item, seen_cl)) return false;
                continue;
            }
            std::vector<const Item*> seen;
            const Type* h = plugin_escape(a, 0, seen);
            if (!h) continue;
            error(at, q(text(f->name)) + " can't be given " + name_of(a) + (h == a ? "" : ", which holds " + name_of(h)) +
                          ": what a plugin keeps or gives back is only memory, which is copied out of its heap or freed with "
                          "it, and " + (h->shared ? "a `Shared` counts its owners outside it"
                                        : h->arena_list ? "an `ArenaList` is tied to an `Arena` outside it"
                                        : h->kind == TypeKind::arena ? "an `Arena` could take chunks from the plugin's heap and keep them past its reset"
                                        : h->kind == TypeKind::pointer ? "a pointer could point into it once it's freed"
                                        : h->kind == TypeKind::struct_ ? "a `@handle` struct stands for something of the system's"
                                        : h->kind == TypeKind::dyn ? "what's behind a `dyn` value isn't known at compile time"
                                                                   : "it would outlive the heap"));
            return false;
        }
        return true;
    }

    // `std.core`'s `Error` as a type, the error any error converts into (CLX-95).
    Type* error_type() const { return error_item_ ? error_item_->declared : nullptr; }

    // Which derived property an interface is, or -1.
    int prop_of(const Item* iface) const {
        for (int p = 0; p < kProps; p++) {
            if (iface && iface == prop_iface_[p]) return p;
        }
        return -1;
    }

    // CLX-143: which operator interface a name is, or -1.
    int operator_named(Name n) const {
        for (int k = 0; k < kOperators; k++) {
            if (n == n_op_iface_[k]) return k;
        }
        return -1;
    }

    // Which operator interface `iface` is, or an instance of, or -1.
    int operator_of(const Item* iface) const {
        if (!iface) return -1;
        const Item* g = iface_root(iface);
        for (int k = 0; k < kOperators; k++) {
            if (g == op_iface_[k]) return k;
        }
        return -1;
    }

    // The operator interface that `op` calls on a struct, an enum or a type parameter, or -1.
    static int operator_index(Op op) {
        switch (op) {
            case Op::add: return 0;
            case Op::sub: return 1;
            case Op::mul: return 2;
            case Op::div: return 3;
            case Op::rem: return 4;
            case Op::neg: return 5;
            default: return -1;
        }
    }

    // A type whose operators are an interface's functions, rather than the built-in ones.
    static bool operator_type(const Type* t) {
        return t->kind == TypeKind::struct_ || t->kind == TypeKind::enum_ || t->kind == TypeKind::param;
    }

    std::string module_name(const Module* m) const {
        std::string s;
        for (std::size_t i = 0; i < m->name.parts.size(); i++) {
            if (i) s += '.';
            s += text(m->name.parts[i]);
        }
        return s;
    }

    bool is_std_module(const Module* m) const {
        if (!m) return false;
        if (m->builtin) return true;
        return !m->name.parts.empty() && text(m->name.parts[0]) == "std";
    }

    bool module_allows_unsafe(const Module* m) const {
        if (!m) return false;
        if (S_.check_opt.sealed) return !m->untrusted;  // where it's from, not what it's called
        if (is_std_module(m)) return true;
        if (S_.check_opt.allow_unsafe_modules.empty()) return false;
        std::string name = module_name(m);
        for (const std::string& allowed : S_.check_opt.allow_unsafe_modules) {
            if (name == allowed) return true;
            if (name.size() > allowed.size() && name.compare(0, allowed.size(), allowed) == 0 && name[allowed.size()] == '.') {
                return true;
            }
        }
        return false;
    }

    // CLX-620: tracks use of `unsafe`, `extern`, or raw pointers outside `std` and blessed SDK
    // glue modules, and rejects them when `--safe-only` is active. Returns false if rejected.
    bool note_unsafe_use(Span sp, const std::string& what) {
        const Module* m = scope_ ? scope_->module : nullptr;
        if (module_allows_unsafe(m)) return true;
        S_.uses_unsafe.store(true, std::memory_order_relaxed);
        if (S_.check_opt.safe_only) {
            if (safe_only_suppress_ > 0) return false;
            if (S_.check_opt.sealed) {
                error(sp, what + " isn't allowed in `--sealed` builds, but in a package whose folder is named with `--trust-package`");
                return false;
            }
            std::string mod = m ? module_name(m) : std::string();
            std::string hint = mod.empty()
                ? "; pass `--allow-unsafe` for a trusted plugin"
                : "; pass `--allow-unsafe` for a trusted plugin, or `--allow-unsafe-module " + mod + "` if this module is SDK ABI glue";
            error(sp, what + " isn't allowed in `--safe-only` builds" + hint);
            return false;
        }
        return true;
    }

    // Whether code in the module being worked on can see `it`: it's `pub`, or it's here.
    bool visible(const Item* it) const { return it->is_pub || it->module == scope_->module; }

    bool field_visible(const Item* s, const FieldDecl& f) const { return f.is_pub || s->module == scope_->module; }

    void private_field(Span at, const Item* s, const FieldDecl& f) {
        error(at, "field " + q(text(f.name)) + " of " + q(text(s->name)) + " is private to " + q(module_name(s->module)));
    }

    void private_member(Span at, const Item* f) {
        error(at, q(text(f->name)) + " is private to " + q(module_name(f->module)));
        note(f->name_span, "it's declared here");
    }

    // Whether other modules can call `f`, so that its signature must show only `pub` types.
    static bool exported(const Item* f) {
        if (f->origin) return false;
        if (f->interface_item && f->impl_type && f->impl_type->kind == TypeKind::param) return f->interface_item->is_pub;
        if (!f->is_pub) return false;
        if (!f->impl_type) return true;
        const Item* owner = f->impl_type->generic ? f->impl_type->generic : f->impl_type->item;
        return !owner || owner->is_pub;
    }

    // The first type `t` mentions that isn't `pub`, which a `pub` signature or field can't show.
    static const Item* private_part(const Type* t) {
        switch (t->kind) {
            case TypeKind::struct_:
            case TypeKind::enum_: {
                const Item* it = t->generic ? t->generic : t->item;
                if (it && !it->is_pub) return it;
                for (const Type* a : t->args) if (const Item* p = private_part(a)) return p;
                return nullptr;
            }
            case TypeKind::optional:
            case TypeKind::array:
            case TypeKind::pointer:
            case TypeKind::list: case TypeKind::deque: case TypeKind::set:
            case TypeKind::slot_map: case TypeKind::handle:
            case TypeKind::sender: case TypeKind::receiver: return private_part(t->elem);
            case TypeKind::map:
                if (const Item* p = private_part(t->key)) return p;
                return private_part(t->elem);
            case TypeKind::tuple:
                for (const Type* e : t->elems) if (const Item* p = private_part(e)) return p;
                return nullptr;
            case TypeKind::fn_:
                for (const Type* e : t->elems) if (const Item* p = private_part(e)) return p;
                return private_part(t->elem);
            default: return nullptr;
        }
    }

    void public_type(const Type* t, Span at, const char* why) {
        if (const Item* it = private_part(t)) error(at, q(text(it->name)) + " isn't `pub`, so " + why);
    }

    // An import and the declaration it clashes with can come from two different attributes.
    // The error already points back to the import's attribute. Point the note back to the other.
    void import_conflict(Span at, const Item* own, bool suggest_alias) {
        std::string msg = q(text(own->name)) + " is already the name of a " + item_kind(own) +
                          " here; Calx doesn't allow shadowing";
        if (suggest_alias && !in_generated(at)) msg += ", but `as` can rename the import";
        error(at, std::move(msg));

        Span defined = own->name_span;
        std::string where = "it's defined here";
        while (in_generated(defined)) {
            const SourceFile& f = ctx_.sources.file(defined.file);
            if (f.generated_at.begin == f.generated_at.end) break;  // a cached stub has no attribute span
            defined = f.generated_at;
            where = q(text(own->name)) + " is defined " + f.generated_by;
        }
        while (in_generated(at)) at = ctx_.sources.file(at.file).generated_at;
        if (at.file != defined.file || at.begin != defined.begin) note(defined, std::move(where));
    }

    // `import a.b` brings the module in as `b`, or what `as` names it, whose `pub` items are then
    // `b.X` (CLX-138).
    void import_module(Scope* here, Item* it) {
        std::string from_name = module_name(it->imported);
        Name last = it->import_path.parts[it->import_path.parts.size() - 1];
        Name local = it->import_alias ? it->import_alias : last;
        Span local_span = it->import_alias ? it->import_alias_span : it->import_path.span;
        if (it->import_alias == last) {
            error(it->import_alias_span, q(from_name + " as " + std::string(text(last))) +
                                             " doesn't rename anything; import it as " + q(from_name));
            return;
        }
        if (is_builtin_name(local)) {
            error(local_span, q(text(local)) + " is a built-in name, so the module needs another: " +
                                  q("import " + from_name + " as " + std::string(text(local)) + "s"));
            return;
        }
        if (auto own = here->items.find(local); own != here->items.end()) {
            import_conflict(local_span, own->second, true);
            return;
        }
        if (auto prev = here->imports.find(local); prev != here->imports.end()) {
            error(local_span, q(text(local)) + " is already imported");
            note(prev->second.span, "it's imported here");
            return;
        }
        if (auto prev = here->modules.find(local); prev != here->modules.end()) {
            error(local_span, q(text(local)) + " is already the name of the module " + q(module_name(prev->second.module)) +
                                  "; `as` can rename this one");
            note(prev->second.span, "it's imported here");
            return;
        }
        for (const auto& [other, imp] : here->modules) {
            if (imp.module != it->imported || imp.generated || it->generated) continue;
            error(local_span, q(from_name) + " is already imported, as " + q(text(other)));
            note(imp.span, "it's imported here");
            return;
        }
        if (it->generated) here->has_generated_imports = true;
        here->modules.emplace(local, Scope::ModuleImport{it->imported, local_span, it->generated, it->generated});
    }

    // `import a.b.{X, Y}` brings `pub` items of `a.b` in by name.
    void resolve_imports(Module* m) {
        Scope* here = scopes_.at(m).get();
        std::unordered_map<Item*, std::pair<Name, Span>> seen_by_item;
        for (Item* it : m->items) {
            if (it->kind != ItemKind::import || !it->imported) continue;
            Scope* from = scopes_.at(it->imported).get();
            std::string from_name = module_name(it->imported);
            if (it->import_names.empty()) {
                import_module(here, it);
                continue;
            }
            for (const ImportName& n : it->import_names) {
                // The name it has here: its own, or the one `as` gives it.
                Name local = n.alias ? n.alias : n.name;
                Span local_span = n.alias ? n.alias_span : n.span;
                if (n.alias == n.name) {
                    error(n.alias_span, q(std::string(text(n.name)) + " as " + std::string(text(n.name))) +
                                            " doesn't rename anything; import it as " + q(text(n.name)));
                    here->failed.insert(local);
                    continue;
                }
                auto found = from->items.find(n.name);
                if (found == from->items.end()) {
                    here->failed.insert(local);
                    // A built-in name the module declares has its error there, which says what's
                    // wrong; `has no` here would only mislead (CLX-207).
                    bool declared = false;
                    if (is_builtin_name(n.name)) {
                        for (const Item* d : it->imported->items) declared |= d->kind != ItemKind::import && d->name == n.name;
                    }
                    if (!declared) error(n.span, q(from_name) + " has no " + q(text(n.name)));
                    continue;
                }
                Item* target = found->second;
                if (!target->is_pub) {
                    error(n.span, q(text(n.name)) + " isn't `pub` in " + q(from_name));
                    note(target->name_span, "it's declared here");
                    here->failed.insert(local);
                    target->used = true;  // that it's never used, as it may not be, would only add to this
                    continue;
                }
                if (auto own = here->items.find(local); own != here->items.end()) {
                    import_conflict(local_span, own->second, !n.alias);
                    continue;
                }
                if (auto prev = here->imports.find(local); prev != here->imports.end()) {
                    error(local_span, q(text(local)) + " is already imported");
                    note(prev->second.span, "it's imported here");
                    continue;
                }
                if (auto prev = here->modules.find(local); prev != here->modules.end()) {
                    error(local_span, q(text(local)) + " is already the name of the module " +
                                          q(module_name(prev->second.module)) + "; `as` can rename the import");
                    note(prev->second.span, "it's imported here");
                    continue;
                }
                // One name for each item: a second would only be a second way to say the same thing.
                // An attribute's code imports what it calls under names of its own, which can
                // be second names for what the module imports.
                if (!it->generated) {
                    if (auto dup = seen_by_item.find(target); dup != seen_by_item.end()) {
                        error(local_span, q(text(n.name)) + " is already imported, as " + q(text(dup->second.first)));
                        note(dup->second.second, "it's imported here");
                        here->failed.insert(local);
                        continue;
                    }
                    seen_by_item.emplace(target, std::make_pair(local, local_span));
                }
                if (it->generated) here->has_generated_imports = true;
                here->imports.emplace(local, Scope::Import{target, local_span, it->generated, it->generated});
            }
        }
    }

    // --- a module's items through its name (CLX-138) --------------------------------------

    // `alias.member`, where `alias` names a module here: the hidden import's name, which is
    // made the first time it's written. No name when `alias` isn't a module.
    Name qualify(Scope* here, Name alias, Name member, Span at) {
        if (gathering_bound_) return Name{};
        auto a = here->modules.find(alias);
        if (a == here->modules.end() || !member) return Name{};
        if (bound_here_.count(alias) && (in_generated(at) || a->second.generated)) return Name{};
        a->second.used = true;
        Name n = ctx_.names.intern(std::string(text(alias)) + "." + std::string(text(member)));
        auto& qmap = local_qualified_ ? *local_qualified_ : qualified_;
        qmap.emplace(n, Qualified{alias, member});
        if (here->imports.count(n)) return n;
        Scope* from = scopes_.at(a->second.module).get();
        auto found = from->items.find(member);
        // What isn't there, or isn't `pub`, is said where it's used, as an unknown name would be.
        if (found == from->items.end() || !found->second->is_pub) return n;
        // One name for each item, as with two imports of it.
        if (qualify_by_item_) {
            if (auto it = qualify_by_item_->find(found->second); it != qualify_by_item_->end()) {
                error(at, q(text(member)) + " is imported by name, so write " + q(text(it->second.first)) + " rather than " +
                              q(text(n)));
                note(it->second.second->span, "it's imported here");
                it->second.second->used = true;
            }
        } else {
            for (auto& [other, imp] : here->imports) {
                if (imp.item != found->second || imp.generated || qmap.count(other)) continue;
                error(at, q(text(member)) + " is imported by name, so write " + q(text(other)) + " rather than " + q(text(n)));
                note(imp.span, "it's imported here");
                imp.used = true;
                break;
            }
        }
        here->imports.emplace(n, Scope::Import{found->second, at, true});
        return n;
    }

    // A path whose first part names a module: its first two parts become the hidden import's
    // name, so `fs.Kind.Dir` is `Kind.Dir` of the module.
    void qualify_path(Scope* here, Path& p) {
        if (p.parts.size() < 2) return;
        Name n = qualify(here, p.parts[0], p.parts[1], p.span);
        if (!n) return;
        std::vector<Name> parts{n};
        for (std::size_t i = 2; i < p.parts.size(); i++) parts.push_back(p.parts[i]);
        p.parts = ctx_.arena.copy(parts);
    }

    void qualify_type(Scope* here, TypeExpr* t) {
        if (!t) return;
        if (t->kind == TypeExprKind::named) qualify_path(here, t->path);
        for (TypeExpr* a : t->args) qualify_type(here, a);
        qualify_type(here, t->inner);
        qualify_type(here, t->error);
        qualify_expr(here, t->length);
    }

    void qualify_pattern(Scope* here, Pattern* p) {
        if (!p) return;
        if (gathering_bound_ && p->kind == PatternKind::binding) bound_here_.insert(p->name);
        qualify_path(here, p->path);
        for (Pattern* e : p->elems) qualify_pattern(here, e);
        for (FieldPattern& f : p->fields) qualify_pattern(here, f.pattern);
        qualify_expr(here, p->value);
        qualify_expr(here, p->end);
    }

    void qualify_params(Scope* here, Slice<Param> params) {
        for (Param& p : params) {
            if (gathering_bound_) bound_here_.insert(p.name);
            qualify_type(here, p.type);
            qualify_expr(here, p.default_value);
        }
    }

    void qualify_expr(Scope* here, Expr* e) {
        if (!e) return;
        // `fs.read`, as a value or called: the name of the hidden import, with any generic
        // arguments, `fs.parse<i32>`, now the name's.
        if (e->kind == ExprKind::field && !e->is_tuple_index && e->lhs->kind == ExprKind::name && e->lhs->parts->type_args.empty()) {
            if (Name n = qualify(here, e->lhs->path.parts[0], e->member, e->span)) {
                e->kind = ExprKind::name;
                std::vector<Name> one{n};
                e->path.parts = ctx_.arena.copy(one);
                e->path.span = e->span;
                e->lhs = nullptr;
                e->member = Name{};
            }
        }
        for (Expr* i : e->parts->interpolations) qualify_expr(here, i);
        for (TypeExpr* t : e->parts->type_args) qualify_type(here, t);
        qualify_expr(here, e->lhs);
        qualify_expr(here, e->rhs);
        qualify_expr(here, e->callee);
        for (Arg& a : e->args) qualify_expr(here, a.value);
        qualify_expr(here, e->parts->trailing);
        if (e->kind == ExprKind::struct_lit) qualify_path(here, e->add(ctx_.arena).type_path);
        for (FieldInit& f : e->parts->fields) qualify_expr(here, f.value);
        for (Expr* x : e->parts->elems) qualify_expr(here, x);
        qualify_expr(here, e->parts->repeat);
        qualify_block(here, e->block);
        qualify_expr(here, e->cond);
        qualify_pattern(here, e->parts->let_pattern);
        qualify_expr(here, e->parts->else_);
        qualify_expr(here, e->parts->scrutinee);
        for (MatchArm& arm : e->parts->arms) {
            qualify_pattern(here, arm.pattern);
            qualify_expr(here, arm.guard);
            qualify_expr(here, arm.body);
        }
        qualify_params(here, e->parts->params);
        qualify_expr(here, e->parts->body);
    }

    void qualify_block(Scope* here, Block* b) {
        if (!b) return;
        for (Stmt* s : b->stmts) {
            qualify_pattern(here, s->pattern);
            qualify_type(here, s->type);
            qualify_expr(here, s->value);
            qualify_expr(here, s->target);
            qualify_expr(here, s->else_);
            qualify_block(here, s->else_block);
            qualify_expr(here, s->cond);
            qualify_block(here, s->body);
            qualify_expr(here, s->pool);
            if (s->item) qualify_item(here, s->item);
        }
        qualify_expr(here, b->tail);
    }

    void qualify_fields(Scope* here, Slice<FieldDecl> fields) {
        for (FieldDecl& f : fields) {
            qualify_type(here, f.type);
            qualify_expr(here, f.default_value);
            for (Attribute& a : f.attributes) for (Arg& g : a.args) qualify_expr(here, g.value);
        }
    }

    void qualify_item(Scope* here, Item* it) {
        for (Attribute& a : it->attributes) for (Arg& g : a.args) qualify_expr(here, g.value);
        for (GenericParam& g : it->generics) {
            for (TypeExpr* b : g.bounds) qualify_type(here, b);
            qualify_type(here, g.const_type);
        }
        qualify_params(here, it->params);
        qualify_type(here, it->result);
        qualify_type(here, it->error);
        qualify_block(here, it->body);
        qualify_fields(here, it->fields);
        for (VariantDecl& v : it->variants) {
            for (TypeExpr* t : v.payload) qualify_type(here, t);
            qualify_fields(here, v.fields);
            qualify_expr(here, v.value);
        }
        qualify_type(here, it->interface);
        qualify_type(here, it->self_type);
        for (Item* m : it->members) qualify_item(here, m);
        qualify_type(here, it->type);
        qualify_expr(here, it->value);
    }

    void qualify_module(Module* m) {
        Scope* here = scopes_.at(m).get();
        if (here->modules.empty()) return;
        std::unordered_map<Item*, std::pair<Name, Scope::Import*>> by_item;
        by_item.reserve(here->imports.size());
        for (auto& [other, imp] : here->imports) {
            if (!imp.generated) by_item.emplace(imp.item, std::make_pair(other, &imp));
        }
        qualify_by_item_ = &by_item;
        bool generated_module = false;
        for (const auto& [n, imp] : here->modules) generated_module |= imp.generated;
        for (Item* it : m->items) {
            if (generated_module || in_generated(it->span)) {
                gathering_bound_ = true;
                qualify_item(here, it);
                gathering_bound_ = false;
            }
            qualify_item(here, it);
            bound_here_.clear();
        }
        qualify_by_item_ = nullptr;
    }

    // `n`, when it's `m.x` for a module `m` with no `pub` item `x`: says so, rather than that
    // `m.x` is unknown, and gives true.
    bool module_item_error(Span at, Name n) {
        auto qn = qualified_.find(n);
        if (qn == qualified_.end()) return false;
        auto a = scope_->modules.find(qn->second.alias);
        if (a == scope_->modules.end()) return false;
        std::string from_name = module_name(a->second.module);
        Name member = qn->second.member;
        Scope* from = scopes_.at(a->second.module).get();
        auto found = from->items.find(member);
        if (found == from->items.end()) {
            error(at, q(from_name) + " has no " + q(text(member)));
        } else {
            error(at, q(text(member)) + " isn't `pub` in " + q(from_name));
            note(found->second->name_span, "it's declared here");
        }
        return true;
    }

    // `n`, when it names a module here, written where a value or a type goes: says so, and
    // gives true.
    bool module_name_error(Span at, Name n, const char* what) {
        auto a = scope_->modules.find(n);
        if (a == scope_->modules.end()) return false;
        mark_used(a->second.used);
        // An example of the kind wanted: a type where a type goes, a function or constant otherwise.
        std::string_view w = what;
        bool type_wanted = w == "a type" || w == "a struct";
        std::string example;
        for (Item* it : a->second.module->items) {
            if (!it->is_pub || !it->name) continue;
            bool fits = w == "an interface" ? it->kind == ItemKind::interface
                        : type_wanted       ? is_type_item(it) || it->kind == ItemKind::type_alias
                                            : it->kind == ItemKind::fn || it->kind == ItemKind::const_;
            if (!fits) continue;
            example = "; write one of its items, as in " + q(std::string(text(n)) + "." + std::string(text(it->name)));
            break;
        }
        error(at, q(text(n)) + " is the module " + q(module_name(a->second.module)) + ", not " + what + example);
        return true;
    }

    // A local or a generic parameter named like a module here: Calx doesn't allow shadowing.
    bool shadows_module(Span at, Name n) {
        auto a = scope_->modules.find(n);
        if (a == scope_->modules.end()) return false;
        error(at, q(text(n)) + " is already the name of the module " + q(module_name(a->second.module)) +
                      "; Calx doesn't allow shadowing, but `as` can rename the import");
        note(a->second.span, "it's imported here");
        mark_used(a->second.used);
        return true;
    }

    // --- reporting -----------------------------------------------------------------------

    void error(Span s, std::string msg) {
        ctx_.diags.error(s, std::move(msg));
        // An instance's errors are ones its generic definition didn't have, so say which use it was.
        if (instance_mode_ && fn_ && fn_->origin) note(fn_->instance_site, "in " + q(instance_name(fn_)) + ", needed here");
    }
    void note(Span s, std::string msg) { ctx_.diags.note(s, std::move(msg)); }
    std::string_view text(Name n) const { return ctx_.names.text(n); }
    std::string name_of(const Type* t) const { return q(t->name); }
    // "an `i32`", "a `u8`": the article goes by how the name is read aloud.
    std::string a_type(const Type* t) const {
        char c = t->name.empty() ? 'x' : t->name[0];
        bool vowel = c == 'i' || c == 'f' || c == 'a' || c == 'e' || c == 'o' || c == 'A' || c == 'E' || c == 'I' ||
                     c == 'O' || c == 'U';
        return (vowel ? "an " : "a ") + q(t->name);
    }
    // The literal as written, with its radix prefix.
    std::string literal_source(const Expr* e) const {
        const SourceFile& f = ctx_.sources.file(e->span.file);
        return f.text.substr(e->span.begin, e->span.end - e->span.begin);
    }
    std::string span_source(Span s) const {
        const SourceFile& f = ctx_.sources.file(s.file);
        return f.text.substr(s.begin, s.end - s.begin);
    }

    void not_yet(Span s, const char* what) { error(s, std::string(what) + " aren't implemented yet"); }

    // --- the module ------------------------------------------------------------------------

    // A module's items are named in C after its path: `geo.shapes` gives `geo_shapes__Square`.
    void set_prefix(Module* m) {
        std::string prefix;
        for (std::size_t i = 0; i < m->name.parts.size(); i++) {
            if (i) prefix += '_';
            prefix += text(m->name.parts[i]);
        }
        // `a.b` and `a_b` would both be `a_b`.
        while (!prefixes_.insert(prefix).second) prefix += '_';
        m->prefix = ctx_.arena.copy(prefix);
    }

    std::string_view c_name(std::initializer_list<std::string_view> parts) { return c_name_in(scope_->module, parts); }

    std::string_view c_name_in(const Module* m, std::initializer_list<std::string_view> parts) {
        std::string s(m->prefix);
        for (std::string_view p : parts) {
            s += "__";
            s += p;
        }
        return unique_c_name(std::move(s));
    }

    std::string_view unique_c_name(std::string s) {
        // Instances' names are made up, so they could meet a written one.
        if (!c_names_.insert(s).second) {
            for (int i = 2;; i++) {
                std::string t = s + "_" + std::to_string(i);
                if (c_names_.insert(t).second) {
                    s = t;
                    break;
                }
            }
        }
        return ctx_.arena.copy(s);
    }

    Type* primitive_name(Name n) const {
        auto it = prim_by_name_.find(n);
        return it == prim_by_name_.end() ? nullptr : it->second;
    }

    bool is_builtin_name(Name n) const {
        return builtin_name_set_.count(n) != 0;
    }

    void declare_item(Item* it) {
        if (is_builtin_name(it->name) && !scope_->module->builtin) {
            error(it->name_span, q(text(it->name)) + " is a built-in name");
            it->used = true;  // nothing can name it, so "never used" would only repeat the error
            return;
        }
        auto [pos, fresh] = scope_->items.emplace(it->name, it);
        if (!fresh) {
            error(it->name_span, q(text(it->name)) + " is already defined");
            note(pos->second->name_span, "the first definition is here");
        }
    }

    // The attributes the compiler knows: `@track_caller` on a function, whose panics then name
    // the place that called it, as a library's checks should (D115), `@export`, which puts a
    // function in the list a library gives the program that opens it (D123), and `@attribute`,
    // which makes a function an attribute itself. Any other is a library's: a function marked
    // `@attribute`, which the compiler ran before checking, adding the code it generated (D57,
    // D124). Those are found once imports are, as are the attributes on fields, which a
    // declaration's own attributes read.
    void check_effects_attribute(Item* it, const Attribute& a, bool named) {
        std::string at = named ? "`@effects`" : "`@deterministic`";
        bool block = it->kind == ItemKind::extern_block;
        if (it->kind != ItemKind::fn && !block) {
            error(a.span, at + " is for a function, or for a block of C functions");
            return;
        }
        if (it->effects_said) {
            error(a.span, "what " + (block ? std::string("this block") : q(text(it->name))) + " may depend on is already said");
            return;
        }
        std::uint16_t bits = 0;
        for (const Arg& arg : a.args) {
            const Expr* e = arg.value;
            bool plain = named && !arg.name && e->kind == ExprKind::string_lit && e->parts->interpolations.empty() &&
                         e->literal->parts.size() == 1;
            std::uint16_t bit = plain ? effect_named(e->literal->parts[0].text) : 0;
            if (bit == fx_given && (it->is_extern || block)) {
                error(arg.span, "a C function's effects are its own, so `\"given\"` isn't for one");
                return;
            }
            if (!bit) {
                std::string all;
                for (int i = 0; i < kEffects; i++) all += "`\"" + std::string(effect_name(i)) + "\"`, ";
                error(arg.span, !named ? "`@deterministic` takes no arguments"
                                       : "`@effects` takes the names of what the function may depend on: " + all + "or `\"given\"`");
                return;
            }
            bits |= bit;
        }
        if (named && a.args.empty()) {
            error(a.span, "`@effects` takes what the function may depend on, such as `@effects(\"clock\")`; for nothing at all, "
                          "it's `@deterministic`");
            return;
        }
        it->effects = bits;
        it->effects_said = true;
        it->effects_at = a.span;
        if (!block) return;
        for (Item* m : it->members) {
            if (m->effects_said) continue;
            m->effects = bits;
            m->effects_said = true;
            m->effects_at = a.span;
        }
    }


    // `@no_alloc`, `@realtime` and the others of contracts.h, which hold a function to what they say.
    void check_contract_attribute(Item* it, const Attribute& a, std::string_view name) {
        std::string at = q("@" + std::string(name));
        std::uint16_t bit = contract_named(name);
        if (it->kind == ItemKind::extern_block || it->is_extern) {
            error(a.span, at + " is checked, and there's nothing of a C function to check; what's known of one is said with "
                               "`@assume(" + std::string(name) + ", reason: \"...\")`");
        } else if (it->kind != ItemKind::fn) {
            error(a.span, at + " is for a function");
        } else if (!a.args.empty()) {
            error(a.span, at + " takes no arguments");
        } else if (it->contracts & bit) {
            error(a.span, at + " is already on " + q(text(it->name)));
        } else {
            if (!it->contracts) it->contracts_at = a.span;
            it->contracts |= bit;
        }
    }

    // `@assume(no_alloc, reason: "...")` on a C function or a block of them: what nothing can check. The
    // names are the contracts', and what else its callers then do: `copies`, `copies_on_device`,
    // `reads_back` and `transfers`.
    void check_assume(Item* it, const Attribute& a) {
        bool block = it->kind == ItemKind::extern_block;
        if (!block && !(it->kind == ItemKind::fn && it->is_extern)) {
            error(a.span, "`@assume` is for a C function, or a block of them; what a function written in Calx does is checked, "
                          "not assumed");
            return;
        }
        if (in_generated(a.span)) {
            error(a.span, "an attribute can't write `@assume`: what a C function does is for whoever declares it to say");
            return;
        }
        if (!note_unsafe_use(a.span, "`@assume`")) return;
        if (it->assumes) {
            error(a.span, "what's assumed of " + (block ? std::string("this block") : q(text(it->name))) + " is already said");
            return;
        }
        std::uint16_t bits = 0;
        std::string_view reason;
        bool has_reason = false;
        for (const Arg& arg : a.args) {
            const Expr* e = arg.value;
            if (arg.name) {
                bool plain = e->kind == ExprKind::string_lit && e->parts->interpolations.empty() && e->literal->parts.size() == 1;
                if (text(arg.name) != "reason" || !plain) {
                    error(arg.span, "`@assume` takes what's assumed, then `reason:` and why that's true, as a string literal");
                    return;
                }
                has_reason = true;
                reason = e->literal->parts[0].text;
                continue;
            }
            std::uint16_t bit = e->kind == ExprKind::name && e->path.parts.size() == 1 ? contract_named(text(e->path.parts[0]), kAssumptions) : 0;
            if (!bit) {
                std::string all;
                for (int i = 0; i < kAssumptions; i++) all += (i ? i + 1 == kAssumptions ? " and " : ", " : "") + q(contract_name(i));
                error(arg.span, "`@assume` takes names of what's assumed, which are " + all);
                return;
            }
            bits |= bit;
        }
        bool says = false;
        for (char c : reason) says = says || (c != ' ' && c != '\t' && c != '\n');
        if (!bits) {
            error(a.span, "`@assume` takes what's assumed, such as `@assume(no_alloc, reason: \"...\")`");
        } else if (!has_reason || !says) {
            error(a.span, "`@assume` needs a reason, since nothing checks it: `reason:` and why it's true, such as what the "
                          "function's documentation says");
        } else {
            it->assumes = bits;
            it->assume_reason = ctx_.arena.copy(std::string(reason));
            if (!block) return;
            for (Item* m : it->members) {
                m->assumes = bits;
                m->assume_reason = it->assume_reason;
            }
        }
    }

    void check_attributes(Item* it, const Item* owner) {
        for (const FieldDecl& f : it->fields) {
            for (const Attribute& a : f.attributes) field_attributes_.push_back(FieldAttribute{it, &a});
        }
        for (const VariantDecl& v : it->variants) {
            for (const FieldDecl& f : v.fields) {
                for (const Attribute& a : f.attributes) field_attributes_.push_back(FieldAttribute{it, &a});
            }
        }
        for (const Attribute& a : it->attributes) {
            std::string_view name = a.name.parts.size() == 1 ? text(a.name.parts[0]) : std::string_view();
            if (name == "attribute") {
                it->used = true;  // the programs that use it are elsewhere
                if (it->kind != ItemKind::fn || it->is_extern) {
                    error(a.span, "`@attribute` is for a function written in Calx, which the compiler runs while compiling");
                } else if (owner) {
                    error(a.span, "`@attribute` is for a function on its own, not one in " +
                                      std::string(owner->kind == ItemKind::impl ? "an `impl`" : "an interface"));
                } else if (it->is_attribute) {
                    error(a.span, "`@attribute` is already on " + q(text(it->name)));
                } else {
                    it->is_attribute = true;
                    std::vector<std::string_view>& reads = attribute_reads_[it];
                    for (const Arg& arg : a.args) {
                        const Expr* e = arg.value;
                        bool plain = !arg.name && e->kind == ExprKind::string_lit && e->parts->interpolations.empty() &&
                                     e->literal->parts.size() == 1;
                        if (!plain) {
                            error(arg.span, "`@attribute` takes the names of the attributes it reads on fields, as "
                                            "string literals, such as `@attribute(\"varint\")`");
                            continue;
                        }
                        reads.push_back(e->literal->parts[0].text);
                    }
                }
                continue;
            }
            if (name == "export") {
                it->used = true;  // what it's on is meant to be exported, even when it can't be
                if (!a.args.empty()) {
                    error(a.span, "`@export` takes no arguments: a library exports a function under its own name");
                } else if (it->kind != ItemKind::fn || it->is_extern) {
                    error(a.span, "`@export` is for a function written in Calx");
                } else if (owner && (owner->kind == ItemKind::interface || owner->kind == ItemKind::impl)) {
                    error(a.span, "`@export` is for a function on its own, not one in " +
                                      std::string(owner->kind == ItemKind::impl ? "an `impl`" : "an interface") +
                                      "; export one that calls it");
                } else if (it->exported) {
                    error(a.span, "`@export` is already on " + q(text(it->name)));
                } else {
                    it->exported = true;
                }
                continue;
            }
            if (name == "export_c") {
                // CLX-333, CLX-334: a function C calls by name, with the C ABI.
                it->used = true;  // C calls it
                if (it->kind != ItemKind::fn || it->is_extern) {
                    error(a.span, "`@export_c` is for a function written in Calx");
                } else if (owner) {
                    error(a.span, "`@export_c` is for a function on its own, not one in " +
                                      std::string(owner->kind == ItemKind::impl ? "an `impl`" : "an interface") +
                                      "; export one that calls it");
                } else if (it->export_c) {
                    error(a.span, "`@export_c` is already on " + q(text(it->name)));
                } else if (!export_c_args(a)) {
                    error(a.span, "`@export_c` takes the name C calls it by, as a string literal, such as `@export_c(\"app_start\")`, "
                                  "or nothing for the function's own name, then `on_panic:` and what it gives back when it "
                                  "panics, such as `@export_c(on_panic: -1)`, or `host: true` for a program's plugin callback");
                } else {
                    it->export_c = true;
                    const Arg* named = !a.args.empty() && !a.args[0].name ? &a.args[0] : nullptr;
                    if (!a.args.empty() && a.args[a.args.size() - 1].name) {
                        const Arg& arg = a.args[a.args.size() - 1];
                        if (text(arg.name) == "host") {
                            it->export_host = true;
                            if (S_.check_opt.c_library || S_.check_opt.library || is_wasm(S_.target)) {
                                error(arg.span, "`host: true` is only for a native program, not a library or plugin; use `@export_c`");
                            }
                        } else it->export_on_panic = arg.value;
                    }
                    it->export_name = named ? named->value->literal->parts[0].text : text(it->name);
                    std::string_view n = it->export_name;
                    bool ident = !n.empty() && !(n[0] >= '0' && n[0] <= '9');
                    for (char c : n) ident = ident && (std::isalnum(static_cast<unsigned char>(c)) || c == '_');
                    Span at = named ? named->span : it->name_span;
                    if (!ident) {
                        error(at, q(n) + " isn't a name C can call: it's letters, digits and `_`, and doesn't start with a digit");
                    } else if (n.substr(0, 3) == "cx_" || n.substr(0, 5) == "calx_") {
                        error(at, "names that start with `cx_` or `calx_` are the runtime's, so a function can't be exported as " + q(n));
                    } else if (CWord w = c_word_kind(n); w == CWord::c || w == CWord::type) {
                        error(at, q(n) + (w == CWord::c ? " is a word of C's, so C can't call a function by it"
                                                        : " is in C's own headers, so C can't call a function by it"));
                    } else if (auto [pos, fresh] = export_c_names_.emplace(n, it); !fresh) {
                        error(at, "a function is already exported to C as " + q(n));
                        note(pos->second->name_span, "that one is here");
                    }
                }
                continue;
            }
            if (name == "test") {
                it->used = true;  // `calx test` runs it
                if (!a.args.empty()) {
                    error(a.span, "`@test` takes no arguments: a test is named by its function");
                } else if (it->kind != ItemKind::fn || it->is_extern) {
                    error(a.span, "`@test` is for a function written in Calx");
                } else if (owner) {
                    error(a.span, "`@test` is for a function on its own, not one in " +
                                      std::string(owner->kind == ItemKind::impl ? "an `impl`" : "an interface"));
                } else if (it->is_test) {
                    error(a.span, "`@test` is already on " + q(text(it->name)));
                } else {
                    it->is_test = true;
                }
                continue;
            }
            if ((name == "deterministic" || name == "effects") && !a.from_library) {
                check_effects_attribute(it, a, name == "effects");
                continue;
            }
            if (contract_named(name) && !a.from_library) {
                check_contract_attribute(it, a, name);
                continue;
            }
            if (name == "assume" && !a.from_library) {
                check_assume(it, a);
                continue;
            }
            if (name == "on_load") {
                // CLX-736: a function a C-ABI library runs as it's loaded.
                it->used = true;  // the library runs it
                if (!a.args.empty()) {
                    error(a.span, "`@on_load` takes no arguments: the library runs the function as it's loaded");
                } else if (it->kind != ItemKind::fn || it->is_extern) {
                    error(a.span, "`@on_load` is for a function written in Calx");
                } else if (owner) {
                    error(a.span, "`@on_load` is for a function on its own, not one in " +
                                      std::string(owner->kind == ItemKind::impl ? "an `impl`" : "an interface") +
                                      "; mark one that calls it");
                } else if (it->on_load) {
                    error(a.span, "`@on_load` is already on " + q(text(it->name)));
                } else {
                    it->on_load = true;
                }
                continue;
            }
            if (name == "link") {
                check_link(it, a);
                continue;
            }
            if (name == "link_name") {
                check_link_name(it, a);
                continue;
            }
            if (name == "import_module") {
                check_import_module(it, a);
                continue;
            }
            if (name == "handle") {
                if (!a.args.empty()) {
                    error(a.span, "`@handle` takes no arguments");
                } else if (it->kind != ItemKind::struct_ || owner) {
                    error(a.span, "`@handle` is for a struct, one that stands for something of the system's, such as an open file");
                } else if (it->is_handle) {
                    error(a.span, "`@handle` is already on " + q(text(it->name)));
                } else {
                    it->is_handle = true;
                }
                continue;
            }
            if (name == "repr" && !a.from_library) {
                check_repr(it, a, owner);
                continue;
            }
            if (name == "inline" || name == "noinline" || name == "cold") {
                std::uint8_t hint = name == "inline" ? 1 : name == "noinline" ? 2 : 3;
                if (!a.args.empty()) {
                    error(a.span, "`@" + std::string(name) + "` takes no arguments");
                } else if (it->kind != ItemKind::fn || it->is_extern) {
                    error(a.span, "`@" + std::string(name) + "` is only for a function written in Calx");
                } else if (owner && owner->kind == ItemKind::interface) {
                    error(a.span, "`@" + std::string(name) + "` is for a function or a type's own method, not an interface's");
                } else if (it->inline_hint != 0) {
                    error(a.span, q(text(it->name)) + " already has an inlining attribute");
                } else {
                    it->inline_hint = hint;
                }
                continue;
            }
            if (name != "track_caller") {
                if (owner) {
                    error(a.span, "an attribute from a library goes on a struct, an enum or a function on its own, not one in " +
                                      std::string(owner->kind == ItemKind::impl ? "an `impl`" : "an interface"));
                } else if (it->kind != ItemKind::struct_ && it->kind != ItemKind::enum_ &&
                           !(it->kind == ItemKind::fn && !it->is_extern)) {
                    error(a.span, "an attribute from a library goes on a struct, an enum or a function");
                } else {
                    attribute_uses_.push_back(AttributeUse{it, &a});
                }
            } else if (!a.args.empty()) {
                error(a.span, "`@track_caller` takes no arguments");
            } else if (it->kind != ItemKind::fn || it->is_extern) {
                error(a.span, "`@track_caller` is only for a function written in Calx");
            } else if (owner && owner->kind == ItemKind::interface) {
                error(a.span, "`@track_caller` is for a function or a type's own method, not an interface's");
            } else if (it->track_caller) {
                error(a.span, "`@track_caller` is already on " + q(text(it->name)));
            } else {
                it->track_caller = true;
            }
        }
    }

    void collect(Module* m) {
        for (Item* it : m->items) {
            it->module = m;
            for (Item* member : it->members) member->module = m;
            if (it->generated) {
                it->used = true;
                for (Item* member : it->members) member->used = true;
            }
            check_attributes(it, nullptr);
            for (Item* member : it->members) check_attributes(member, it);
            switch (it->kind) {
                case ItemKind::fn:
                    if (it->is_extern) {
                        collect_extern(it);
                        continue;
                    }
                    it->type_params = make_params(it);
                    if (!it->body) {
                        error(it->name_span, "function " + q(text(it->name)) + " needs a body");
                        continue;
                    }
                    declare_item(it);
                    it->c_name = c_name({text(it->name)});
                    all_fns_.push_back(it);
                    break;
                case ItemKind::struct_:
                    if (it->is_tuple_struct) not_yet(it->span, "wrapper structs");
                    declare_item(it);
                    it->c_name = c_name({text(it->name)});
                    it->type_params = make_params(it);
                    it->declared = T.make_struct(it, generic_name(it));
                    make_identity(it);
                    structs_.push_back(it);
                    break;
                case ItemKind::const_:
                    declare_item(it);
                    it->c_name = c_name({text(it->name)});
                    consts_.push_back(it);
                    break;
                case ItemKind::impl:
                    it->type_params = make_params(it);
                    for (Item* m : it->members) {
                        if (m->kind != ItemKind::fn) continue;
                        // A method's own parameters come after the impl's, and can't reuse their names.
                        std::vector<Type*> all(it->type_params.begin(), it->type_params.end());
                        for (const GenericParam& g : m->generics) {
                            for (const GenericParam& outer : it->generics) {
                                if (g.name == outer.name) {
                                    error(g.span, q(text(g.name)) + " is already a parameter of the impl; Calx doesn't allow shadowing");
                                }
                            }
                        }
                        for (Type* own : make_params(m)) all.push_back(own);
                        m->type_params = ctx_.arena.copy(all);
                    }
                    impls_.push_back(it);
                    break;
                case ItemKind::import: break;  // resolve_imports
                case ItemKind::enum_:
                    declare_item(it);
                    it->c_name = c_name({text(it->name)});
                    it->type_params = make_params(it);
                    it->declared = T.make_enum(it, generic_name(it));
                    make_identity(it);
                    enums_.push_back(it);
                    break;
                case ItemKind::interface: {
                    declare_item(it);
                    // `Self` is a parameter of every function in the interface, bounded by it, and
                    // a generic interface's own parameters come after it: `From<T>` is `Self, T`.
                    Type* self = T.make_param("Self");
                    param_names_[self] = n_Self_;
                    std::vector<Type*> params{self};
                    for (Type* p : make_params(it)) params.push_back(p);
                    it->type_params = ctx_.arena.copy(params);
                    std::vector<Type*> own(params.begin() + 1, params.end());
                    std::vector<Item*> bound{iface_instance(it, own)};
                    self->bounds = ctx_.arena.copy(bound);
                    // A generic function's own parameters come after the interface's (CLX-72).
                    for (Item* m : it->members) {
                        if (m->kind != ItemKind::fn || m->generics.empty()) continue;
                        for (const GenericParam& g : m->generics) {
                            for (const GenericParam& outer : it->generics) {
                                if (g.name == outer.name) {
                                    error(g.span, q(text(g.name)) + " is already a parameter of the interface; Calx doesn't allow shadowing");
                                }
                            }
                        }
                        std::vector<Type*> all(params.begin(), params.end());
                        for (Type* p : make_params(m)) all.push_back(p);
                        m->type_params = ctx_.arena.copy(all);
                    }
                    interfaces_.push_back(it);
                    break;
                }
                case ItemKind::type_alias:
                    // `type Pt = (f64, f64)`: another name for a type, which is that type (CLX-436).
                    declare_item(it);
                    // A second one of the name has that error, which "never used" would only repeat.
                    if (auto d = scope_->items.find(it->name); d == scope_->items.end() || d->second != it) it->used = true;
                    it->type_params = make_params(it);
                    if (!it->type_bounds.empty()) {
                        std::string named = it->self_type ? span_source(it->self_type->span) : "(f64, f64)";
                        error(it->type_bounds[0]->span, "a type alias has no bounds, which are for an interface's associated "
                                                        "types; write " + q("type " + std::string(text(it->name)) + " = " + named));
                        it->used = true;
                    }
                    if (!it->self_type) {
                        error(it->name_span, "give the type alias " + q(text(it->name)) + " the type it names, as in " +
                                                 q("type " + std::string(text(it->name)) + " = (f64, f64)"));
                        it->declared = T.error;
                        it->used = true;
                    }
                    aliases_.push_back(it);
                    break;
                case ItemKind::extern_block: {
                    bool rejected = !note_unsafe_use(it->span, "`extern`");
                    if (rejected) safe_only_suppress_++;
                    for (Item* member : it->members) {
                        if (member->kind != ItemKind::fn) {
                            error(member->span, "an `extern` block holds only C functions");
                            continue;
                        }
                        if (member->import_module.empty() && !it->import_module.empty()) {
                            member->import_module = it->import_module;
                        }
                        collect_extern(member);
                    }
                    if (rejected) safe_only_suppress_--;
                    break;
                }
                case ItemKind::attribute_block: not_yet(it->span, "attribute blocks"); break;
            }
        }
    }

    void resolve_fields(Item* s) {
        InModule in(*this, s);
        if (s->resolved || s->resolving) return;
        s->resolving = true;
        Item* saved = current_item_;
        std::size_t mark = push_env(s);
        std::unordered_map<Name, Span> seen;
        for (FieldDecl& f : s->fields) {
            if (!seen.emplace(f.name, f.span).second) {
                error(f.span, "field " + q(text(f.name)) + " is already declared");
                note(seen[f.name], "the first declaration is here");
            }
            current_item_ = s;
            // A struct's field can be a pointer, which only `unsafe` code reads or writes (CLX-332).
            f.resolved = resolve_type(f.type, true);
            if (s->is_pub && f.is_pub) public_type(f.resolved, f.type->span, "a `pub` field of a `pub` struct can't hold it");
        }
        pop_env(mark);
        current_item_ = saved;
        s->resolving = false;
        s->resolved = true;
        if (s->repr_c) check_repr_fields(s);
        report_unused_params(s, "isn't used by any field");
        fill_unfilled(s);
    }

    void check_defaults(Item* s) {
        InModule in(*this, s);
        std::size_t before = ctx_.diags.error_count();
        std::size_t mark = push_env(s);
        for (FieldDecl& f : s->fields) {
            if (!f.default_value) continue;
            // A pointer's default is `null_ptr()`, as C's structs have for what's left out. Nothing
            // is reached through it, so the default needs no `unsafe`, and neither does a literal
            // that leaves the field to it.
            const Expr* v = f.default_value;
            if (f.resolved && f.resolved->kind == TypeKind::pointer && v->kind == ExprKind::call &&
                v->callee->kind == ExprKind::name && v->callee->path.parts.size() == 1 &&
                text(v->callee->path.parts[0]) == "null_ptr") {
                bool used = unsafe_used_;
                unsafe_depth_++;
                check(f.default_value, f.resolved);
                unsafe_depth_--;
                unsafe_used_ = used;
                continue;
            }
            // A literal of constants is known as a constant is, so it can be one too (CLX-248).
            Type* t = check(f.default_value, f.resolved);
            if (!is_bad(t) && !known(f.default_value)) {
                error(f.default_value->span, "a field's default must be a constant, or an array, tuple or struct literal of constants");
            }
        }
        pop_env(mark);
        if (!s->type_params.empty() && ctx_.diags.error_count() != before) failed_generics_.insert(s);
    }

    // An instance's copies of the defaults. Its generic struct's defaults were checked first, so a
    // struct with errors has them reported once.
    void check_instance_defaults(Type* t) {
        if (failed_generics_.count(t->generic) || deep_reported_.count(t->generic)) return;
        bool pushed = filling_.empty() || filling_.back() != t;
        if (pushed) filling_.push_back(t);
        struct Pop { std::vector<Type*>& v; bool on; ~Pop() { if (on) v.pop_back(); } } pop{filling_, pushed};
        InModule in(*this, t->item);
        std::size_t mark = push_env(t->item);
        for (FieldDecl& f : t->item->fields) {
            if (f.default_value) check(f.default_value, f.resolved);
        }
        pop_env(mark);
    }

    static bool is_type_item(const Item* it) { return it->kind == ItemKind::struct_ || it->kind == ItemKind::enum_; }

    void resolve_enum(Item* en) {
        InModule in(*this, en);
        if (en->resolved || en->resolving) return;
        en->resolving = true;
        Item* saved_item = current_item_;
        std::size_t mark = push_env(en);
        Type* t = en->declared;
        if (en->variants.empty()) error(en->name_span, "an enum needs at least one variant");
        std::unordered_map<Name, Span> seen;
        bool has_data = false;
        current_item_ = en;
        for (VariantDecl& v : en->variants) {
            if (!seen.emplace(v.name, v.span).second) {
                error(v.span, "variant " + q(text(v.name)) + " is already declared");
                note(seen[v.name], "the first declaration is here");
            }
            std::vector<Type*> types;
            for (TypeExpr* p : v.payload) {
                types.push_back(resolve_type(p));
                if (en->is_pub) public_type(types.back(), p->span, "a `pub` enum's variants can't hold it");
            }
            std::unordered_map<Name, Span> fields;
            for (FieldDecl& f : v.fields) {
                if (!fields.emplace(f.name, f.span).second) {
                    error(f.span, "field " + q(text(f.name)) + " is already declared");
                }
                f.resolved = resolve_type(f.type);
                if (en->is_pub) public_type(f.resolved, f.type->span, "a `pub` enum's variants can't hold it");
                types.push_back(f.resolved);
                if (f.default_value) error(f.default_value->span, "a variant's fields can't have defaults");
            }
            if (v.has_fields && v.fields.empty()) error(v.span, "a variant without data needs no braces");
            for (std::size_t i = 0; i < types.size(); i++) {
                if (types[i]->kind == TypeKind::unit || types[i]->kind == TypeKind::never) {
                    error(v.span, "a variant can't hold " + name_of(types[i]));
                    types[i] = T.error;
                }
            }
            v.types = ctx_.arena.copy(types);
            if (!types.empty()) has_data = true;
        }
        pop_env(mark);
        current_item_ = saved_item;
        t->has_data = has_data;
        if (en->repr) {
            Type* r = resolve_type(en->repr);
            if (!is_bad(r) && (!is_int(r) || r->is_usize)) {
                error(en->repr->span, "an enum's representation must be an integer type such as `u8`");
            } else if (!is_bad(r) && has_data) {
                error(en->repr->span, "only an enum without data can have a representation");
            } else if (!is_bad(r)) {
                t->repr = r;
            }
        }
        bool explicit_repr = t->repr != nullptr;
        if (!t->repr) {
            std::size_t n = en->variants.size();
            t->repr = n <= 256 ? T.u8 : n <= 65536 ? T.u16 : T.u32;
        }
        // The tags count up from 0, or from the last value given, as in C.
        std::uint64_t next = 0;
        bool next_ok = true;
        std::unordered_map<std::uint64_t, const VariantDecl*> values;
        for (VariantDecl& v : en->variants) {
            if (v.value) {
                if (!explicit_repr) {
                    error(v.value->span, "give the enum a representation, such as " +
                                             q("enum " + std::string(text(en->name)) + ": u8") + ", to set its values");
                    check(v.value, nullptr);
                } else {
                    Type* vt = check(v.value, t->repr);
                    if (!is_bad(vt) && !v.value->has_bits) {
                        error(v.value->span, "a variant's value must be a constant");
                    } else if (!is_bad(vt)) {
                        next = v.value->const_bits;
                        next_ok = true;
                    }
                }
            } else if (!next_ok) {
                error(v.span, "the value of " + q(text(v.name)) + " would overflow " + name_of(t->repr));
            }
            v.tag = next;
            auto [pos, fresh] = values.emplace(next, &v);
            if (!fresh && next_ok) {
                error(v.span, q(text(v.name)) + " has the same value as " + q(text(pos->second->name)));
            }
            if (next == source_range(t->repr).pos) {
                next_ok = false;
            } else {
                std::uint64_t mask = t->repr->bits == 64 ? UINT64_MAX : (std::uint64_t{1} << t->repr->bits) - 1;
                next = ((next + 1) & mask);
                if (t->repr->is_signed && (next >> (t->repr->bits - 1)) & 1) next |= ~mask;
            }
        }
        en->resolving = false;
        en->resolved = true;
        report_unused_params(en, "isn't used by any variant");
        fill_unfilled(en);
    }

    std::uint32_t find_variant(const Type* t, Name n) {
        ensure_filled(t);
        for (std::uint32_t i = 0; i < t->item->variants.size(); i++) {
            if (t->item->variants[i].name == n) return i;
        }
        return UINT32_MAX;
    }

    std::string variant_text(const Type* t, std::uint32_t i) const {
        const Item* en = t->item->resolved ? t->item : t->generic ? t->generic : t->item;
        if (t->is_result) return std::string(text(en->variants[i].name));  // `ok` and `err`, written alone
        std::string_view owner = t->generic && t->item == t->generic ? text(t->generic->name) : t->name;
        return std::string(owner) + "." + std::string(text(en->variants[i].name));
    }

    // An interface's functions are generic over `Self`. One with a body is a default, which is
    // checked once for every `Self` and copied for each type that doesn't write its own.

    void collect_interface(Item* it) {
        InModule in(*this, it);
        Type* self = it->type_params[0];
        std::unordered_map<Name, Item*> seen;
        for (Item* m : it->members) {
            if (m->kind != ItemKind::fn && m->kind != ItemKind::const_ && m->kind != ItemKind::type_alias) {
                error(m->span, "an interface holds functions, constants and types");
                continue;
            }
            if (!seen.emplace(m->name, m).second) {
                error(m->name_span, q(text(m->name)) + " is already in " + q(text(it->name)));
                continue;
            }
            if (m->kind == ItemKind::type_alias) continue;  // resolve_assoc_decls
            m->interface_item = it;
            m->impl_type = self;
            if (m->is_unsafe) error(m->name_span, "an interface's functions can't be `unsafe`");
            for (Param& p : m->params) {
                if (!p.default_value) continue;
                error(p.default_value->span, "an interface's functions can't have defaults; the types implementing it can give theirs");
                p.default_value = nullptr;
            }
            if (m->kind == ItemKind::const_) {
                if (!m->type) {
                    error(m->name_span, untyped_const(m));
                    m->declared = T.error;
                    continue;
                }
                Type* saved = current_impl_type_;
                current_impl_type_ = self;
                std::size_t env_mark = push_env(it);
                m->declared = resolve_type(m->type);
                pop_env(env_mark);
                current_impl_type_ = saved;
                continue;
            }
            if (m->generics.empty()) m->type_params = it->type_params;
            m->c_name = c_name({text(it->name), text(m->name)});
            check_signature(m);
            if (m->body) all_fns_.push_back(m);
        }
        report_unused_params(it, "isn't used by any of its members");
    }

    // `fn area(self) -> f64`, with `Self` as `t`, for messages.
    std::string signature_text(const Item* f, const Subst& s) {
        std::string out = "fn " + std::string(text(f->name)) + "(";
        for (std::size_t i = 0; i < f->params.size(); i++) {
            const Param& p = f->params[i];
            if (i) out += ", ";
            const char* mode = p.mode == ParamMode::mut ? "mut " : p.mode == ParamMode::own ? "own " : "";
            Type* t = p.local ? subst(p.local->type, s) : T.error;
            if (p.is_self) out += p.mode == ParamMode::read ? std::string("self") : "self: " + std::string(mode) + std::string(t->name);
            else out += std::string(text(p.name)) + ": " + mode + std::string(t->name);
        }
        out += ")";
        Type* r = subst(f->result_type, s);
        if (r && r->kind != TypeKind::unit) out += " -> " + std::string(r->name);
        return out;
    }

    // An impl's function must have exactly the interface's signature, with its type for `Self`,
    // parameter names included, since calls can name their arguments.
    void check_conforms(Item* m, Item* want, Type* t, Item* iface) {
        Subst s = iface_subst(iface, t);
        // A generic function's own parameters, in order: the interface's for the impl's.
        std::size_t own = want->generics.size();
        if (m->generics.size() != own) {
            error(m->name_span, q(text(m->name)) + " takes " + std::to_string(own) + (own == 1 ? " generic parameter" : " generic parameters") +
                                    " in " + q(iface_text(iface)) + ", so its impl does too");
            return;
        }
        std::vector<Type*> theirs, mine;
        for (std::size_t k = 0; k < own; k++) {
            Type* w = want->type_params[want->type_params.size() - own + k];
            Type* x = m->type_params[m->type_params.size() - own + k];
            // A length parameter's is one too, and a type's a type (CLX-324).
            if (w->length_param != x->length_param) {
                error(param_spans_[x], q(text(m->name)) + "'s " + q(x->name) + " is " +
                                           (w->length_param ? "a length, `const " + std::string(x->name) + ": usize`,"
                                                            : "a type,") +
                                           " in " + q(iface_text(iface)) + ", so it is in its impl too");
                param_used_[x] = true;  // so it isn't "never used" on top of this
                return;
            }
            s[w] = x;
            theirs.push_back(w);
            mine.push_back(x);
        }
        // The interface's bounds are all a caller through it knows of, so the impl can't need more.
        Subst back;
        for (std::size_t k = 0; k < own; k++) back[mine[k]] = theirs[k];
        for (std::size_t k = 0; k < own; k++) {
            Type* x = mine[k];
            Type* w = theirs[k];
            std::string lack;
            auto flag = [&](bool need, bool has, const char* name) {
                if (need && !has) lack += (lack.empty() ? "" : ", ") + q(name);
            };
            flag(x->copy_bound, w->copy_bound, "Copy");
            flag(x->equal_bound, w->equal_bound || w->hash_bound || w->order_bound || w->java_hash_bound, "Equal");
            flag(x->display_bound, w->display_bound, "Display");
            flag(x->hash_bound, w->hash_bound, "Hash");
            flag(x->order_bound, w->order_bound, "Order");
            flag(x->java_hash_bound, w->java_hash_bound, "JavaHash");
            flag(x->send_bound, w->send_bound, "Send");
            for (Item* b : x->bounds) {
                Item* need = subst_iface(b, back);
                if (std::find(w->bounds.begin(), w->bounds.end(), need) == w->bounds.end()) {
                    lack += (lack.empty() ? "" : ", ") + q(iface_text(need));
                }
            }
            if (!lack.empty()) {
                error(param_spans_[x], q(text(m->name)) + "'s " + q(x->name) + " needs " + lack + ", which " + q(iface_text(iface)) +
                                           " doesn't give its " + q(w->name) + ", so a call through the interface couldn't have it");
            }
        }
        bool ok = m->params.size() == want->params.size();
        for (std::size_t i = 0; ok && i < m->params.size(); i++) {
            const Param& a = m->params[i];
            const Param& b = want->params[i];
            ok = a.mode == b.mode && a.is_self == b.is_self && a.name == b.name && a.local && b.local &&
                 (is_bad(a.local->type) || is_bad(b.local->type) || a.local->type == subst(b.local->type, s));
        }
        Type* r = subst(want->result_type, s);
        ok = ok && (m->result_type == r || is_bad(m->result_type) || is_bad(r));
        if (!ok) {
            error(m->name_span, q(text(m->name)) + " doesn't match " + q(iface_text(iface)) + ", which declares it as " +
                                    q(signature_text(want, s)));
            if (!want->module->builtin) note(want->name_span, "it's declared here");
        }
    }

    // `unsafe impl Send for S {}` (CLX-333): `Send` is worked out from what a type holds, and a
    // pointer isn't, since nothing says what it points at can be used from another thread. Code that
    // knows, as a struct holding a C library's context that the library lets any thread use, says so.
    // `unsafe impl<T: Send> Send for S<T> {}` says it of a generic struct, for every `T` that's `Send`.
    bool send_impl(Item* impl) {
        const TypeExpr* i = impl->interface;
        bool names_send = i && i->kind == TypeExprKind::named && i->path.parts.size() == 1 && i->args.empty() &&
                          text(i->path.parts[0]) == "Send" && !find_item(i->path.parts[0]);
        if (!names_send) {
            if (impl->is_unsafe) {
                error(impl->span, "only `Send` is implemented with `unsafe impl`: `unsafe impl Send for S {}`");
                return true;
            }
            return false;
        }
        if (!impl->is_unsafe) {
            error(i->span, "`Send` is worked out from what a type holds; a struct whose fields hold pointers is `Send` only "
                           "when the code vouches for what they point at, with `unsafe impl Send for S {}`");
            return true;
        }
        if (!impl->members.empty()) {
            error(impl->span, "`unsafe impl Send for S {}` is empty: `Send` has no functions");
            return true;
        }
        std::size_t mark = push_env(impl);
        Type* t = resolve_type(impl->self_type);
        pop_env(mark);
        if (is_bad(t)) return true;
        Item* s = t->generic ? t->generic : t->item;
        if (t->kind != TypeKind::struct_ || s->module != scope_->module) {
            error(impl->self_type->span, "`unsafe impl Send` is for a struct, in its own module");
            return true;
        }
        if (!send_impl_covers(impl, s, t)) return true;
        if (s->send_vouched) {
            error(impl->span, q(text(s->name)) + " is already vouched for as `Send`");
            return true;
        }
        note_unsafe_use(impl->span, "`unsafe impl`");
        s->send_vouched = true;
        use_item(s);
        return true;
    }

    // Whether `unsafe impl Send` for `t` is for every type the struct `s` takes that's `Send`, as
    // that's what a `Send` struct is known by: whether its types are.
    bool send_impl_covers(const Item* impl, const Item* s, const Type* t) {
        for (Type* p : impl->type_params) {
            if (std::find(t->args.begin(), t->args.end(), p) == t->args.end()) {
                error(param_spans_[p], "generic parameter " + q(p->name) + " must appear in the impl's type, " + name_of(t));
                return false;
            }
        }
        std::unordered_set<const Type*> seen;
        for (std::size_t i = 0; i < t->args.size(); i++) {
            Type* p = t->args[i];
            if (p->kind != TypeKind::param || p->assoc_base || !seen.insert(p).second) {
                error(impl->self_type->span, "`unsafe impl Send` for a generic struct is for every type it takes: " +
                                                 q(send_impl_text(s)));
                return false;
            }
            if (p->length_param) continue;
            if (!p->send_bound) {
                error(param_spans_[p], "a thread that has " + a_type(t) + " can reach its " + q(p->name) + ", so " + q(p->name) +
                                           " has to be `Send` too: " + q(send_impl_text(s)));
                return false;
            }
            Type* own = s->type_params[i];
            std::vector<Item*> had(own->bounds.begin(), own->bounds.end());
            bool more = p->call || (p->copy_bound && !own->copy_bound) || (p->equal_bound && !own->equal_bound) ||
                        (p->display_bound && !own->display_bound) || (p->hash_bound && !own->hash_bound) ||
                        (p->order_bound && !own->order_bound) || (p->java_hash_bound && !own->java_hash_bound);
            for (Item* b : p->bounds) more = more || std::find(had.begin(), had.end(), b) == had.end();
            if (more) {
                error(param_spans_[p], "`unsafe impl Send` asks only that " + q(p->name) + " is `Send`; a bound the struct needs goes on " +
                                           q(text(s->name)) + " itself");
                return false;
            }
        }
        return true;
    }

    // How a struct that takes types is vouched for: `unsafe impl<T: Send, const N: usize> Send for S<T, N> {}`.
    std::string send_impl_text(const Item* s) const {
        std::string names;
        for (const Type* p : s->type_params) names += (names.empty() ? "" : ", ") + std::string(p->name);
        return "unsafe impl<" + params_text(s, true) + "> Send for " + std::string(text(s->name)) + "<" + names + "> {}";
    }

    // The parameters of the generic struct `s` as an `impl` of it writes them, with the bounds the
    // struct has, and with `Send` too for `send`.
    std::string params_text(const Item* s, bool send) const {
        std::string out;
        for (const Type* p : s->type_params) {
            if (!out.empty()) out += ", ";
            if (p->length_param) {
                out += "const " + std::string(p->name) + ": usize";
                continue;
            }
            std::string bounds;
            auto add = [&](std::string b) { bounds += (bounds.empty() ? "" : " + ") + b; };
            if (send || p->send_bound) add("Send");
            if (p->copy_bound) add("Copy");
            if (p->equal_bound) add("Equal");
            if (p->display_bound) add("Display");
            if (p->hash_bound) add("Hash");
            if (p->order_bound) add("Order");
            if (p->java_hash_bound) add("JavaHash");
            for (const Item* b : p->bounds) add(iface_text(b));
            out += std::string(p->name) + (bounds.empty() ? "" : ": " + bounds);
        }
        return out;
    }

    ImplInfo* collect_impl(Item* impl) {
        InModule in(*this, impl);
        if (send_impl(impl)) return nullptr;
        Item* iface = nullptr;
        std::size_t mark = push_env(impl);
        if (impl->interface) iface = resolve_interface(impl->interface);
        Type* t = resolve_type(impl->self_type);
        pop_env(mark);
        if (impl->interface && !iface) return nullptr;
        if (is_bad(t)) return nullptr;
        // Every parameter must be in the type, or a use couldn't tell what it stands for.
        for (Type* p : impl->type_params) {
            std::vector<Type*> one{p};
            if (!mentions_any(t, Slice<Type*>(ctx_.arena.copy(one)))) {
                error(param_spans_[p], "generic parameter " + q(p->name) + " must appear in the impl's type, " + name_of(t));
            }
        }
        bool nominal = t->kind == TypeKind::struct_ || t->kind == TypeKind::enum_;
        if (prop_of(iface) >= 0 && !nominal) {
            error(impl->self_type->span, name_of(t) + "'s " + q(text(iface->name)) +
                                             " is built in; only a struct or an enum can write its own");
            return nullptr;
        }
        if (!iface && !nominal) {
            error(impl->self_type->span, "methods can only be added to structs and enums declared in this module");
            return nullptr;
        }
        // An impl is in the module of its type or its interface, so there's one place to look
        // for it, and two modules can't both implement an interface for a type.
        const Item* owner = nominal ? (t->generic ? t->generic : t->item) : nullptr;
        bool type_here = owner && owner->module == scope_->module;
        if (!iface && nominal && !type_here) {
            error(impl->self_type->span, "methods for " + name_of(t) + " go in its module, " + q(module_name(owner->module)));
            return nullptr;
        }
        if (iface && !type_here && iface->module != scope_->module) {
            error(impl->self_type->span, "an impl of " + q(text(iface->name)) + " for " + name_of(t) + " goes in " +
                                             q(text(iface->name)) + "'s module, " + q(module_name(iface->module)) +
                                             (owner ? ", or in " + name_of(t) + "'s, " + q(module_name(owner->module)) : std::string()));
            return nullptr;
        }
        if (iface && !nominal && !is_numeric(t) && t->kind != TypeKind::bool_ && t->kind != TypeKind::char_ &&
            t->kind != TypeKind::rune && t->kind != TypeKind::str && t->kind != TypeKind::string &&
            t->kind != TypeKind::list && t->kind != TypeKind::array) {
            not_yet(impl->self_type->span, "interfaces for this kind of type");
            return nullptr;
        }
        auto& same_head = impls_by_head_[head(t)];
        if (iface) {
            if (iface_root(iface) == from_iface_ && iface->type_args[0] == t) {
                error(impl->interface->span, "a value is already its own type; `try` passes " + name_of(t) +
                                                 " up as it is, so it needs no " + q(iface_text(iface)));
                return nullptr;
            }
            // Two impls of `From` are separate interfaces when their arguments differ.
            auto args_unify = [&](Item* pattern, Item* actual, Subst& s, const Slice<Type*>& vars) {
                for (std::size_t k = 0; k < pattern->type_args.size(); k++) {
                    if (!unify(pattern->type_args[k], actual->type_args[k], s, vars)) return false;
                }
                return true;
            };
            for (ImplInfo* other : same_head) {
                if (!other->iface || iface_root(other->iface) != iface_root(iface)) continue;
                Subst a, b;
                Slice<Type*> theirs = other->impl->type_params, mine = impl->type_params;
                if ((unify(other->self, t, a, theirs) && args_unify(other->iface, iface, a, theirs)) ||
                    (unify(t, other->self, b, mine) && args_unify(iface, other->iface, b, mine))) {
                    error(impl->self_type->span, q(iface_text(iface)) + " is already implemented for " + name_of(t));
                    note(other->impl->self_type->span, "the other impl is here");
                    return nullptr;
                }
            }
        }
        impl_infos_.push_back(std::make_unique<ImplInfo>());
        ImplInfo* info = impl_infos_.back().get();
        info->impl = impl;
        info->self = t;
        info->iface = iface;
        impl->interface_item = iface;
        // Its associated types, which are worked out when something first names them.
        for (Item* m : impl->members) {
            if (m->kind != ItemKind::type_alias) continue;
            if (!iface) {
                error(m->span, "a type in an impl gives an interface's associated type, so it goes in an impl of the interface");
                continue;
            }
            Item* want = assoc_member(iface, m->name);
            if (!want) {
                error(m->name_span, q(text(m->name)) + " isn't a type of " + q(text(iface->name)));
                continue;
            }
            if (!m->generics.empty()) not_yet(m->generics[0].span, "generic associated types");
            if (!m->type_bounds.empty()) {
                error(m->type_bounds[0]->span, "the interface gives the bounds of " + q(text(m->name)) + "; an impl says which type it is");
            }
            if (!m->self_type) {
                error(m->name_span, "say which type " + q(text(m->name)) + " is: " + q("type " + std::string(text(m->name)) + " = i32"));
                continue;
            }
            if (!info->types.emplace(m->name, m).second) {
                error(m->name_span, name_of(t) + " already has a type named " + q(text(m->name)) + " here");
                continue;
            }
            m->interface_item = iface;
        }
        impls_by_head_[head(t)].push_back(info);
        return info;
    }

    void collect_impl_members(ImplInfo* info) {
        Item* impl = info->impl;
        InModule in(*this, impl);
        Item* iface = info->iface;
        Type* t = info->self;
        auto& same_head = impls_by_head_[head(t)];
        for (auto& [n, m] : info->types) impl_assoc(info, m);
        for (Item* m : impl->members) {
            Item* want = nullptr;
            if (m->kind == ItemKind::type_alias) continue;
            if (iface) {
                if (m->kind != ItemKind::fn && m->kind != ItemKind::const_) {
                    error(m->span, "an impl of an interface holds its functions, constants and types");
                    continue;
                }
                want = interface_member(iface, m->name);
                if (!want) {
                    error(m->name_span, q(text(m->name)) + " isn't part of " + q(text(iface->name)) + "; put it in a separate " +
                                            q("impl " + std::string(t->name)) + " block");
                    continue;
                }
                if (want->kind != m->kind) {
                    error(m->name_span, q(text(m->name)) + " is a " + (want->kind == ItemKind::fn ? "function" : "constant") +
                                            " in " + q(text(iface->name)));
                    continue;
                }
                if (m->is_unsafe) {
                    error(m->name_span, q(text(m->name)) + " implements " + q(text(iface->name)) +
                                            ", whose functions can be called anywhere, so it can't be `unsafe`");
                }
                m->interface_item = iface;
                // CLX-145: an operator's impl can name the place that used the operator, since
                // every `a / b` is a call of the impl the checker finds, in a generic instance too.
                // Other interfaces' functions are also called by the code the compiler writes, for
                // a map's hashing or a string's `Display`, which has no place to give. Once `dyn`
                // comes, a call through it passes its own place, as a direct call does.
                if (m->track_caller && operator_of(iface) < 0 && !indexing(iface)) {
                    Span at = m->name_span;
                    for (const Attribute& a : m->attributes) {
                        if (a.name.parts.size() == 1 && text(a.name.parts[0]) == "track_caller") at = a.span;
                    }
                    error(at, "`@track_caller` is for a function, a type's own method, or an operator's or `Index`'s impl, such as " +
                                  q("Div") + "'s, not " + q(text(iface->name)) + "'s");
                    m->track_caller = false;
                }
            } else if (m->kind != ItemKind::fn) {
                error(m->span, "an impl block holds only functions for now");
                continue;
            }
            if (info->members.count(m->name)) {
                error(m->name_span, name_of(t) + " already has " + (m->kind == ItemKind::fn ? "a function" : "a constant") +
                                        " named " + q(text(m->name)) + " here");
                continue;
            }
            // A list's or a primitive's own names would hide the impl's or be hidden by it: a
            // list's `len` came first in `xs.len()` but not in a generic `x.len()`, and `i64.parse`
            // came first in a generic `T.parse(...)`, which then gave an `i64?` (CLX-270).
            if (const char* what = own_name(t, text(m->name))) {
                error(m->name_span, name_of(t) + " has " + what + " " + q(text(m->name)) + " of its own, so its impl of " +
                                        q(iface ? iface_text(iface) : std::string(t->name)) +
                                        " can't have one; give the interface's another name");
                info->used = true;  // so it isn't "never used" on top of this
                continue;
            }
            // Every value has these, and theirs are what a call finds, so the type's own would never run. One
            // that's private is an error as it's never used, and this says why; a `pub` one has always been let be.
            if (!iface && !m->is_pub && m->kind == ItemKind::fn && !m->params.empty() && m->params[0].name == n_self_ &&
                (m->name == n_copy_ || m->name == n_cmp_ || m->name == n_java_hash_)) {
                error(m->name_span, m->name == n_copy_ ? "`x.copy()` always gives a copy of `x`, so this method could never be "
                                                         "called; give it another name"
                                    : m->name == n_cmp_ ? "`a.cmp(b)` always compares by `Order`, so this method could never be "
                                                          "called; implement `Order`, or give it another name"
                                                        : "`x.java_hash()` always gives Java's hash, so this method could never "
                                                          "be called; give it another name");
                m->used = true;
                info->used = true;
                continue;
            }
            // An interface's members carry its name in C, so a profile or a stack trace says which
            // impl ran: `Lift__Up__go` and `Lift__Down__go`.
            std::string owner = mangle(t);
            if (iface) owner += "__" + iface_mangle(iface);
            if (m->kind == ItemKind::const_) {
                m->c_name = c_name({owner, text(m->name)});
                m->impl_type = t;
                m->result_type = subst(want->declared, iface_subst(iface, t));
                info->members.emplace(m->name, m);
                consts_.push_back(m);
                continue;
            }
            if (!m->body) {
                error(m->name_span, "function " + q(text(m->name)) + " needs a body");
                continue;
            }
            m->impl_type = t;
            m->c_name = c_name({owner, text(m->name)});
            if (t->kind == TypeKind::struct_) {
                ensure_filled(t);
                for (const FieldDecl& f : t->item->fields) {
                    if (f.name == m->name) {
                        error(m->name_span, q(text(m->name)) + " is both a field and a method of " + name_of(t));
                        note(f.span, "the field is here");
                    }
                }
            }
            if (t->kind == TypeKind::enum_ && find_variant(t, m->name) != UINT32_MAX) {
                error(m->name_span, q(text(m->name)) + " is both a variant and a function of " + name_of(t));
            }
            // Two blocks for overlapping types can't both have the name. Against the type's
            // interfaces, that's checked once every impl is known (check_one_name).
            bool clash = false;
            for (ImplInfo* other : same_head) {
                if (other == info || iface || other->iface || !other->members.count(m->name)) continue;
                Subst a, b;
                if (unify(other->self, t, a, other->impl->type_params) || unify(t, other->self, b, impl->type_params)) {
                    error(m->name_span, name_of(t) + " already has a function named " + q(text(m->name)));
                    note(other->members[m->name]->name_span, "the first one is here");
                    clash = true;
                }
            }
            if (clash) continue;
            info->members.emplace(m->name, m);
            check_signature(m);
            if (want) check_conforms(m, want, t, iface);
            all_fns_.push_back(m);
        }
        if (iface) {
            // A constant the impl leaves out takes the interface's default, worked out for its
            // type, so `Self.SIDES` in it is the impl's (CLX-72).
            for (Item* w : iface->members) {
                if (w->kind != ItemKind::const_ || !w->value || info->members.count(w->name) || !w->declared) continue;
                Item* c = ctx_.arena.make<Item>(*w);
                c->value = clone(w->value);
                c->type = nullptr;
                c->declared = nullptr;
                c->interface_item = iface;
                c->impl_type = t;
                c->c_name = c_name({mangle(t) + "__" + iface_mangle(iface), text(w->name)});
                c->result_type = subst(w->declared, iface_subst(iface, t));
                c->generated = true;
                info->members.emplace(w->name, c);
                consts_.push_back(c);
            }
            std::string missing;
            for (Item* w : iface->members) {
                bool needed = (w->kind == ItemKind::fn && !w->body) || w->kind == ItemKind::const_;
                bool has = w->kind == ItemKind::type_alias ? info->types.count(w->name) != 0 : info->members.count(w->name) != 0;
                if ((needed || w->kind == ItemKind::type_alias) && !has) missing += (missing.empty() ? "" : ", ") + q(text(w->name));
            }
            if (!missing.empty()) {
                error(impl->self_type->span, "the impl of " + q(iface_text(iface)) + " for " + name_of(t) + " is missing " + missing);
            }
        }
    }

    // A type has one function of each name, as in Java: its own impls can't reuse a name an
    // interface it implements gives it, a default included, so `x.name()` means one thing.
    // Replacing a default goes in the interface's impl.
    void check_one_name() {
        for (const auto& own : impl_infos_) {
            if (own->iface) continue;
            for (ImplInfo* other : impls_by_head_[head(own->self)]) {
                if (!other->iface) continue;
                Subst a, b;
                if (!unify(other->self, own->self, a, other->impl->type_params) &&
                    !unify(own->self, other->self, b, own->impl->type_params)) {
                    continue;
                }
                for (Item* m : own->impl->members) {
                    auto mine = own->members.find(m->name);
                    if (m->kind != ItemKind::fn || mine == own->members.end() || mine->second != m) continue;
                    Item* theirs = nullptr;
                    if (auto f = other->members.find(m->name); f != other->members.end()) theirs = f->second;
                    Item* d = interface_member(other->iface, m->name);
                    bool is_default = !theirs && d && d->kind == ItemKind::fn && d->body;
                    if (is_default) theirs = d;
                    if (!theirs) continue;
                    std::string iface = std::string(text(other->iface->name));
                    error(m->name_span, name_of(own->self) + " gets " + q(text(m->name)) + " from " + q(iface) +
                                            ", so its own impl can't have one; " +
                                            (is_default ? "to replace the default, put it in the " +
                                                              q("impl " + iface + " for " + std::string(own->self->name)) + " block"
                                                        : std::string("rename one of them")));
                    note(theirs->name_span, "this is the other");
                }
            }
        }
    }

    // --- generics ------------------------------------------------------------------------
    //
    // A generic item is checked once, with each parameter a type of its own that allows only what
    // its bounds give it. Each use with real types makes an instance: a copy of the item with the
    // types in place, which is checked again and emitted like any other item (D26).

    // What a name on a type, `t.name` or `T.name`, turned out to be.
    struct Member {
        Item* fn = nullptr;
        Item* konst = nullptr;
        Subst s;  // what the member's parameters stand for, as far as the type says
        bool ambiguous = false;
        Item* iface = nullptr;  // the interface it's from, or null for the type's own impls
    };

    // A function from the type's own impls is seen where it's `pub` or written; one from an
    // interface, wherever the interface is.
    bool member_visible(const Member& m) const { return m.iface || !m.fn || visible(m.fn); }

    Slice<Type*> make_params(Item* it) {
        std::vector<Type*> out;
        for (GenericParam& g : it->generics) {
            // A length parameter stands for an array's length in a function's, a type's or an
            // impl's instances (CLX-323, CLX-324). An interface's is left out: it would make
            // `dyn I<8>`, an instance of an interface over a length, for no use yet.
            bool refused = g.is_const && it->kind != ItemKind::fn && it->kind != ItemKind::struct_ &&
                           it->kind != ItemKind::enum_ && it->kind != ItemKind::impl && it->kind != ItemKind::type_alias;
            if (refused) {
                error(g.span, std::string(it->kind == ItemKind::interface ? "an interface" : "this") +
                                  " can't have a length parameter, `const " + std::string(text(g.name)) +
                                  ": usize`; a function, a struct, an enum, an impl or a type alias can");
            }
            Type* p = g.is_const ? T.make_length_param(text(g.name)) : T.make_param(text(g.name));
            param_used_[p] = refused ? 1 : 0;  // pre-populated so parallel workers never insert
            param_names_[p] = g.name;
            param_spans_[p] = g.span;
            param_owner_[p] = it;
            param_decls_.push_back({p, &g});
            out.push_back(p);
        }
        return ctx_.arena.copy(out);
    }

    std::string_view generic_name(const Item* it) {
        if (it->type_params.empty()) return text(it->name);
        std::string s(text(it->name));
        s += '<';
        for (std::size_t i = 0; i < it->type_params.size(); i++) {
            if (i) s += ", ";
            s += it->type_params[i]->name;
        }
        s += '>';
        return ctx_.arena.copy(s);
    }

    // A generic struct or enum's own type is its parameters applied to itself, `Pair<A, B>`. It
    // appears only inside the declaration; uses elsewhere are instances.
    void make_identity(Item* it) {
        if (it->type_params.empty()) return;
        Type* t = it->declared;
        t->generic = it;
        t->args = it->type_params;
        t->open = true;
        std::vector<Type*> key(it->type_params.begin(), it->type_params.end());
        type_instances_.emplace(std::make_pair(it, key), t);
    }

    bool is_identity(const Type* t) const { return t->generic && t->item == t->generic; }

    // Whether a type's name as a pattern writes it, `Shape` in `Shape.Poly(p)`, names `t`: the
    // type, or a generic type's name, for any of its instances (CLX-325).
    bool names_type(const Type* named, const Type* t) const {
        return named == t || (t->generic && named->generic == t->generic && is_identity(named));
    }

    // Every generic parameter's name and bounds, once every interface is declared.
    void resolve_params() {
        std::unordered_map<Item*, std::unordered_map<Name, Span>> seen;
        for (auto& [p, g] : param_decls_) {
            InModule in(*this, param_owner_[p]);
            auto& names = seen[param_owner_[p]];
            if (!names.emplace(g->name, g->span).second) {
                error(g->span, "generic parameter " + q(text(g->name)) + " is already declared");
                note(names[g->name], "the first declaration is here");
                // Either one could be the one meant, so neither is reported as unused.
                for (Type* other : param_owner_[p]->type_params) {
                    if (param_names_[other] == g->name) param_used_[other] = true;
                }
            } else if (Item* it = may_hide_module_name(g->span, g->name) ? nullptr : find_item(g->name)) {
                error(g->span, q(text(g->name)) + " is already the name of a " + item_kind(it) +
                                   "; Calx doesn't allow shadowing");
            } else if (!may_hide_module_name(g->span, g->name) && shadows_module(g->span, g->name)) {
            } else if (is_builtin_name(g->name)) {
                error(g->span, q(text(g->name)) + " is a built-in name");
            }
            if (g->is_const) {
                // `const N: usize`: an array's length, so a `usize` (CLX-323).
                Type* t = resolve_type(g->const_type);
                if (!is_bad(t) && t != T.usize) {
                    error(g->const_type->span, "a length parameter is an array's length, so it's a `usize`, not " + a_type(t));
                }
                continue;
            }
            // A bound can mention the other parameters: `U: From<T>`.
            std::size_t env_mark = push_env(param_owner_[p]);
            resolve_bounds(p, g->bounds, g->name);
            pop_env(env_mark);
        }
    }

    // A parameter's bounds, or an associated type's: the interfaces, the derived properties, and
    // an `Fn` bound.
    void resolve_bounds(Type* p, const Slice<TypeExpr*>& written, Name name) {
        std::vector<Item*> bounds;
        for (TypeExpr* b : written) {
            // `Fn(A) -> R`: what a closure or a function passed for it is called as (CLX-98).
            if (b->kind == TypeExprKind::fn && b->callable) {
                callable_ok_ = true;
                Type* call = resolve_type(b);
                callable_ok_ = false;
                if (is_bad(call)) continue;
                if (p->call) {
                    error(b->span, q(text(name)) + " already has an `Fn` bound");
                    continue;
                }
                bool read = true;
                for (std::uint8_t m : call->modes) read = read && m == static_cast<std::uint8_t>(ParamMode::read);
                if (!read) {
                    error(b->span, "a closure's parameters are only read, so `Fn` takes no `mut` or `own`");
                    continue;
                }
                if (call->elem->is_result) {
                    error(b->span, "a closure can't fail yet, so `Fn` takes no `!`");
                    continue;
                }
                p->call = call;
                p->call_mut = b->callable_mut;
                continue;
            }
            // The derived properties, which every type that can have them has without an impl.
            bool* flag = nullptr;
            if (b->kind == TypeExprKind::named && b->path.parts.size() == 1 && b->args.empty()) {
                Name n = b->path.parts[0];
                flag = n == n_Copy_ ? &p->copy_bound : n == n_Equal_ ? &p->equal_bound
                     : n == n_Display_ ? &p->display_bound : n == n_Hash_ ? &p->hash_bound
                     : n == n_Order_ ? &p->order_bound : n == n_JavaHash_ ? &p->java_hash_bound
                     : n == n_Send_ ? &p->send_bound : nullptr;
            }
            if (flag) {
                if (*flag) error(b->span, q(text(b->path.parts[0])) + " is already a bound of " + q(text(name)));
                *flag = true;
                continue;
            }
            Item* iface = resolve_interface(b);
            if (!iface) continue;
            if (std::find(bounds.begin(), bounds.end(), iface) != bounds.end()) {
                error(b->span, q(iface_text(iface)) + " is already a bound of " + q(text(name)));
                continue;
            }
            bounds.push_back(iface);
        }
        p->bounds = ctx_.arena.copy(bounds);
    }

    // --- associated types (CLX-72) ------------------------------------------------------------
    //
    // `type Item` in an interface is a type each impl gives, `type Item = i32`. `C.Item` names it
    // for a type `C`: a real type's impl gives it, and for a parameter it's a parameter of its
    // own, with the bounds the interface gives it, `type Item: Display`, until an instance says
    // what `C` is.

    // The interface's associated type `n`, or null.
    static Item* assoc_member(const Item* iface, Name n) {
        for (Item* m : iface_root(iface)->members) {
            if (m->kind == ItemKind::type_alias && m->name == n) return m;
        }
        return nullptr;
    }

    // Each `type Item: Bounds` of an interface, as `Self.Item`.
    void resolve_assoc_decls(Item* it) {
        InModule in(*this, it);
        Type* self = it->type_params[0];
        for (Item* m : it->members) {
            if (m->kind != ItemKind::type_alias || m->declared) continue;
            if (!m->generics.empty()) not_yet(m->generics[0].span, "generic associated types");
            if (m->self_type) not_yet(m->self_type->span, "defaults for an interface's types");
            m->interface_item = it;
            Type* p = projection(self, self->bounds[0], m);
            m->declared = p;
            Type* saved = current_impl_type_;
            current_impl_type_ = self;
            std::size_t mark = push_env(it);
            resolve_bounds(p, m->type_bounds, m->name);
            pop_env(mark);
            current_impl_type_ = saved;
        }
    }

    // `base.Item` while `base` is a parameter, or another type that mentions one: a parameter
    // with the bounds the interface gives the type.
    Type* projection(Type* base, Item* iface, Item* m) {
        std::unique_lock<std::recursive_mutex> lock(S_.type_inst_mu, std::defer_lock);
        if (S_.parallel) lock.lock();
        Arena& a = S_.parallel ? S_.shared_arena : ctx_.arena;
        auto key = std::make_tuple(base, iface, m);
        if (auto f = projections_.find(key); f != projections_.end()) return f->second;
        Type* p = T.make_param(a.copy(std::string(base->name) + "." + std::string(text(m->name))));
        p->assoc_base = base;
        p->item = iface;
        p->assoc = m;
        projections_.emplace(key, p);
        if (Type* d = m->declared; d && d != p) {
            p->copy_bound = d->copy_bound;
            p->equal_bound = d->equal_bound;
            p->display_bound = d->display_bound;
            p->hash_bound = d->hash_bound;
            p->order_bound = d->order_bound;
            p->java_hash_bound = d->java_hash_bound;
            p->send_bound = d->send_bound;
            Subst s = iface_subst(iface, base);
            std::vector<Item*> bounds;
            for (Item* b : d->bounds) bounds.push_back(subst_iface(b, s));
            p->bounds = a.copy(bounds);
        }
        return p;
    }

    // The type `base` gives the interface's associated type `m`.
    Type* assoc_type(Type* base, Item* iface, Item* m, Span site, bool report) {
        if (is_bad(base)) return T.error;
        if (base->kind == TypeKind::param) return projection(base, iface, m);
        if (auto found = impls_by_head_.find(head(base)); found != impls_by_head_.end()) {
            for (ImplInfo* info : found->second) {
                Subst s;
                if (!impl_matches(info, base, iface, s)) continue;
                auto v = info->types.find(m->name);
                if (v == info->types.end()) return T.error;  // the impl says it's missing
                return subst(impl_assoc(info, v->second), s);
            }
        }
        if (base->open) return projection(base, iface, m);
        if (report) {
            error(site, name_of(base) + " doesn't implement " + q(iface_text(iface)) + ", so it has no " + q(text(m->name)));
        }
        return T.error;
    }

    // What an impl's `type Item = ...` says, worked out the first time it's needed.
    Type* impl_assoc(ImplInfo* info, Item* m) {
        if (m->declared) return m->declared;
        if (m->resolving) {
            error(m->name_span, q(text(m->name)) + " is defined through itself");
            return m->declared = T.error;
        }
        m->resolving = true;
        InModule in(*this, info->impl);
        std::size_t mark = push_env(info->impl);
        Type* saved = current_impl_type_;
        current_impl_type_ = info->self;
        Type* v = resolve_type(m->self_type);
        current_impl_type_ = saved;
        pop_env(mark);
        m->resolving = false;
        if (v->kind == TypeKind::unit || v->kind == TypeKind::never) {
            error(m->self_type->span, name_of(v) + " can't be an associated type");
            v = T.error;
        }
        m->declared = v;
        Item* want = assoc_member(info->iface, m->name);
        if (!is_bad(v) && want && want->declared) {
            std::vector<Type*> one{want->declared};
            check_bounds(ctx_.arena.copy(one), {v}, m->self_type->span, q(iface_text(info->iface)));
        }
        return v;
    }

    // `C.Item`, `Self.Item` or `Bag.Item`, or null when `C` isn't a type, so the path is
    // something else.
    Type* assoc_path(TypeExpr* t) {
        Name b = t->path.parts[0], n = t->path.parts[1];
        Type* base = nullptr;
        // An instance's parameter is its type, and the definition said what was wrong already.
        bool instance = false;
        if (b == n_Self_ && current_impl_type_) {
            base = current_impl_type_;
        } else if (Type* p = env_type(b)) {
            base = p;
            instance = p->kind != TypeKind::param;
        } else if (Type* prim = primitive_name(b)) {
            base = prim;
        } else if (Item* it = find_item(b); it && is_type_item(it) && it->type_params.empty()) {
            base = it->declared;
            if (it != current_item_) mark_used(it->used);
            named_in(it, t->span.file);
        }
        if (!base) return nullptr;
        if (is_bad(base)) return T.error;
        Item* iface = nullptr;
        Item* member = nullptr;
        bool ambiguous = false;
        auto consider = [&](Item* i) {
            Item* m = assoc_member(i, n);
            if (!m || i == iface) return;
            if (member) ambiguous = true;
            iface = i;
            member = m;
        };
        if (base->kind == TypeKind::param) {
            for (Item* bound : base->bounds) consider(bound);
        } else if (auto found = impls_by_head_.find(head(base)); found != impls_by_head_.end()) {
            for (ImplInfo* info : found->second) {
                Subst u;
                if (!info->iface || !unify(info->self, base, u, info->impl->type_params)) continue;
                consider(subst_iface(info->iface, u));
            }
        }
        if (instance && (ambiguous || !member)) return T.error;
        if (ambiguous) {
            error(t->span, q(text(n)) + " is a type of more than one interface " + name_of(base) + " implements");
            return T.error;
        }
        if (!member) {
            std::string hint;
            if (base->kind == TypeKind::param && !base->assoc_base) {
                hint = base->bounds.empty() ? "; give it a bound whose interface has one, as in " + q("<" + std::string(base->name) + ": Container>")
                                            : "; none of its bounds' interfaces has one";
            }
            error(t->span, name_of(base) + " has no type " + q(text(n)) + hint);
            return T.error;
        }
        return assoc_type(base, iface, member, t->span, !instance);
    }

    // `Shape`, or `From<IoError>`: the interface, with its arguments if it's generic.
    Item* resolve_interface(TypeExpr* t) {
        if (t->kind != TypeExprKind::named || t->path.parts.size() != 1) {
            error(t->span, "a bound must be an interface");
            return nullptr;
        }
        if (at_cursor(t->path.parts[0])) {
            complete_interface();
            return nullptr;
        }
        Item* it = find_item(t->path.parts[0]);
        if (!it || it->kind != ItemKind::interface) {
            if (!it && (module_item_error(t->span, t->path.parts[0]) ||
                        module_name_error(t->span, t->path.parts[0], "an interface"))) {
                return nullptr;
            }
            error(t->span, q(path_text(t->path)) + (!it ? " isn't defined" : " isn't an interface"));
            return nullptr;
        }
        mark_used(it->used);
        std::size_t n = it->type_params.size() - 1;
        std::string name(text(it->name));
        if (t->args.size() != n) {
            if (t->args.empty()) {
                error(t->span, q(name) + " is generic; give its " + (n == 1 ? "type" : "types") + ", as in " + q(name + "<...>"));
            } else if (n == 0) {
                error(t->args[0]->span, q(name) + " isn't generic");
            } else {
                error(t->span, q(name) + " takes " + std::to_string(n) + (n == 1 ? " type" : " types") + ", but " +
                                   std::to_string(t->args.size()) + (t->args.size() == 1 ? " was given" : " were given"));
            }
            for (TypeExpr* a : t->args) resolve_type(a);
            return nullptr;
        }
        std::vector<Type*> args;
        bool bad = false;
        for (TypeExpr* a : t->args) {
            Type* x = resolve_type(a);
            if (x->kind == TypeKind::unit || x->kind == TypeKind::never) {
                error(a->span, name_of(x) + " can't be a generic argument");
                x = T.error;
            }
            bad = bad || is_bad(x);
            args.push_back(x);
        }
        if (bad) return nullptr;
        if (!check_bounds(own_params(it), args, t->span, q(name))) return nullptr;
        return iface_instance(it, args);
    }

    // --- generic interfaces (D103) -------------------------------------------------------------
    //
    // `From<IoError>` is the generic interface `From` with its arguments: an item of its own, made
    // once for each list of arguments, so two uses of the same ones are the same pointer. Its
    // members are the generic interface's, with `Self` and its parameters for what it's used with.
    // A plain interface is its own instance.

    Item* iface_instance(Item* g, const std::vector<Type*>& args) {
        if (args.empty()) return g;
        std::unique_lock<std::recursive_mutex> lock(S_.type_inst_mu, std::defer_lock);
        if (S_.parallel) lock.lock();
        Arena& a = S_.parallel ? S_.shared_arena : ctx_.arena;
        auto key = std::make_pair(g, args);
        if (auto it = iface_instances_.find(key); it != iface_instances_.end()) return it->second;
        Item* it = a.make<Item>(*g);
        it->origin = g;
        it->type_args = a.copy(args);
        iface_instances_.emplace(key, it);
        return it;
    }

    static Item* iface_root(Item* i) { return i->origin ? i->origin : i; }
    static const Item* iface_root(const Item* i) { return i->origin ? i->origin : i; }

    // A generic interface's own parameters, after `Self`.
    static Slice<Type*> own_params(const Item* iface) {
        const Item* g = iface_root(iface);
        return Slice<Type*>({g->type_params.data + 1, g->type_params.count - 1});
    }

    // What `Self` and the interface's parameters stand for in its members.
    Subst iface_subst(const Item* inst, Type* self) {
        const Item* g = iface_root(inst);
        Subst s{{g->type_params[0], self}};
        for (std::size_t k = 0; k < inst->type_args.size(); k++) s.emplace(g->type_params[k + 1], inst->type_args[k]);
        return s;
    }

    Item* subst_iface(Item* i, const Subst& s) {
        if (i->type_args.empty() || s.empty()) return i;
        std::vector<Type*> args;
        for (Type* a : i->type_args) args.push_back(subst(a, s));
        return iface_instance(iface_root(i), args);
    }

    // `From<IoError>`, for messages.
    std::string iface_text(const Item* i) const {
        std::string s(text(iface_root(i)->name));
        if (i->type_args.empty()) return s;
        s += '<';
        for (std::size_t k = 0; k < i->type_args.size(); k++) {
            if (k) s += ", ";
            s += i->type_args[k]->name;
        }
        return s + '>';
    }

    // `From_IoError`, in C names, so a type's impls of `From` don't meet.
    std::string iface_mangle(const Item* i) const {
        std::string s(text(iface_root(i)->name));
        for (Type* a : i->type_args) s += "_" + mangle(a);
        return s;
    }

    // A parameter that nothing mentions can't be worked out from a use, so it's an error (D63).
    void report_unused_params(Item* it, const char* why) {
        if (it->origin) return;
        for (Type* p : it->type_params) {
            if (param_owner_[p] != it || param_used_[p]) continue;
            error(param_spans_[p], "generic parameter " + q(p->name) + " " + why);
        }
    }

    std::size_t push_env(const Item* it) {
        std::size_t mark = env_.size();
        const Item* o = it->origin ? it->origin : it;
        for (std::size_t i = 0; i < o->type_params.size(); i++) {
            Type* p = o->type_params[i];
            env_.push_back({param_names_[p], it->origin ? it->type_args[i] : p, p});
        }
        return mark;
    }

    void pop_env(std::size_t mark) { env_.resize(mark); }

    // A bound's interface, such as `From<E>`, for the types the instance being checked is made for, or
    // null when it isn't a generic one or its types aren't known here.
    Item* bound_with_types(Item* bound) {
        if (!bound || bound->type_args.empty()) return nullptr;
        Subst s;
        for (std::size_t i = env_.size(); i-- > 0;) s.emplace(env_[i].param, env_[i].second);
        Item* here = subst_iface(bound, s);
        for (Type* a : here->type_args) if (a->open || is_bad(a)) return nullptr;
        return here;
    }

    Type* env_type(Name n) {
        for (std::size_t i = env_.size(); i-- > 0;) {
            if (env_[i].first != n) continue;
            Type* t = env_[i].second;
            if (t->kind == TypeKind::param) {
                if (auto it = param_used_.find(t); it != param_used_.end()) {
                    std::atomic_ref<std::uint8_t> r(it->second);
                    if (!r.load(std::memory_order_relaxed)) r.store(1, std::memory_order_relaxed);
                }
            }
            return t;
        }
        return nullptr;
    }

    static bool contains(const Slice<Type*>& vars, const Type* t) {
        for (Type* v : vars) if (v == t) return true;
        return false;
    }

    // Whether `t` mentions one of `vars` that `s` doesn't give yet.
    static bool unresolved(const Type* t, const Slice<Type*>& vars, const Subst& s) {
        if (!t->open) return false;
        switch (t->kind) {
            case TypeKind::param:
                if (t->assoc_base) {
                    if (unresolved(t->assoc_base, vars, s)) return true;
                    for (Type* a : t->item->type_args) if (unresolved(a, vars, s)) return true;
                    return false;
                }
                return contains(vars, t) && !s.count(const_cast<Type*>(t));
            case TypeKind::array:
                if (t->size && unresolved(t->size, vars, s)) return true;
                return unresolved(t->elem, vars, s);
            case TypeKind::optional: case TypeKind::list: case TypeKind::deque: case TypeKind::set:
            case TypeKind::slot_map: case TypeKind::handle: case TypeKind::sender: case TypeKind::receiver:
                return unresolved(t->elem, vars, s);
            case TypeKind::map: return unresolved(t->key, vars, s) || unresolved(t->elem, vars, s);
            case TypeKind::tuple:
                for (Type* e : t->elems) if (unresolved(e, vars, s)) return true;
                return false;
            case TypeKind::fn_:
                for (Type* e : t->elems) if (unresolved(e, vars, s)) return true;
                return unresolved(t->elem, vars, s);
            case TypeKind::struct_: case TypeKind::enum_:
                for (Type* a : t->args) if (unresolved(a, vars, s)) return true;
                return false;
            case TypeKind::dyn:
                for (Type* a : t->item->type_args) if (unresolved(a, vars, s)) return true;
                return false;
            default: return false;
        }
    }

    static bool mentions_any(const Type* t, const Slice<Type*>& vars) { return unresolved(t, vars, Subst{}); }

    Subst binding(const Slice<Type*>& params, const std::vector<Type*>& args) {
        Subst s;
        for (std::size_t i = 0; i < params.size() && i < args.size(); i++) s.emplace(params[i], args[i]);
        return s;
    }

    // `t` with the parameters in `s` replaced.
    Type* subst(Type* t, const Subst& s) {
        if (!t || !t->open || s.empty()) return t;
        switch (t->kind) {
            case TypeKind::param: {
                auto it = s.find(t);
                if (it != s.end()) return it->second;
                if (t->assoc_base) {
                    Type* b = subst(t->assoc_base, s);
                    Item* i = subst_iface(t->item, s);
                    if (b == t->assoc_base && i == t->item) return t;
                    return assoc_type(b, i, t->assoc, Span{}, false);
                }
                return t;
            }
            case TypeKind::optional: return T.optional_of(subst(t->elem, s));
            case TypeKind::array:
                if (t->size) {
                    // `[T; N]`: an instance's `N` is a `length`, which makes the array of it.
                    auto it = s.find(t->size);
                    return T.array_sized(subst(t->elem, s), it != s.end() ? it->second : t->size);
                }
                return T.array_of(subst(t->elem, s), t->length);
            case TypeKind::list:
                return t->heap         ? T.heap_of(subst(t->elem, s))
                       : t->shared     ? T.shared_of(subst(t->elem, s))
                       : t->boxed      ? T.box_of(subst(t->elem, s))
                       : t->arena_list ? T.arena_list_of(subst(t->elem, s))
                                       : T.list_of(subst(t->elem, s));
            case TypeKind::deque: return T.deque_of(subst(t->elem, s));
            case TypeKind::slot_map: return T.slot_map_of(subst(t->elem, s));
            case TypeKind::handle: return T.handle_of(subst(t->elem, s));
            case TypeKind::sender: return T.sender_of(subst(t->elem, s));
            case TypeKind::receiver: return T.receiver_of(subst(t->elem, s));
            case TypeKind::map: return T.map_of(subst(t->key, s), subst(t->elem, s), t->table);
            case TypeKind::set: return T.set_of(subst(t->elem, s), t->table);
            case TypeKind::pointer: return T.pointer_of(subst(t->elem, s), t->is_const);
            case TypeKind::tuple: {
                std::vector<Type*> elems;
                for (Type* e : t->elems) elems.push_back(subst(e, s));
                return T.tuple_of(elems);
            }
            case TypeKind::fn_: {
                std::vector<Type*> params;
                for (Type* e : t->elems) params.push_back(subst(e, s));
                return T.fn_of(params, std::vector<std::uint8_t>(t->modes.begin(), t->modes.end()), subst(t->elem, s), t->unsafe_fn,
                               t->c_abi);
            }
            case TypeKind::struct_: case TypeKind::enum_: {
                std::vector<Type*> args;
                for (Type* a : t->args) args.push_back(subst(a, s));
                return instance_type(t->generic, args);
            }
            case TypeKind::dyn: {
                std::vector<Type*> args;
                for (Type* a : t->item->type_args) args.push_back(subst(a, s));
                return dyn_type(iface_instance(iface_root(t->item), args));
            }
            default: return t;
        }
    }

    // Matches `pattern`, which can mention the parameters in `vars`, against `actual`, binding them
    // in `s`. A parameter already bound must match what it's bound to.
    bool unify(Type* pattern, Type* actual, Subst& s, const Slice<Type*>& vars) {
        if (is_bad(actual) || is_bad(pattern) || actual->kind == TypeKind::never) return true;
        if (pattern->kind == TypeKind::param && pattern->assoc_base) {
            // `C.Item` matches what it is once `C` is known.
            Type* r = subst(pattern, s);
            if (r == pattern) return pattern == actual;
            return unify(r, actual, s, vars);
        }
        if (pattern->kind == TypeKind::param && contains(vars, pattern)) {
            auto it = s.find(pattern);
            if (it == s.end()) {
                s.emplace(pattern, actual);
                return true;
            }
            return it->second == actual;
        }
        if (!pattern->open) return pattern == actual;
        if (pattern->kind != actual->kind || pattern->table != actual->table || pattern->heap != actual->heap ||
            pattern->boxed != actual->boxed || pattern->shared != actual->shared || pattern->arena_list != actual->arena_list) {
            return false;
        }
        switch (pattern->kind) {
            case TypeKind::optional: case TypeKind::list: case TypeKind::deque: case TypeKind::set:
            case TypeKind::slot_map: case TypeKind::handle: case TypeKind::sender: case TypeKind::receiver:
                return unify(pattern->elem, actual->elem, s, vars);
            case TypeKind::map: return unify(pattern->key, actual->key, s, vars) && unify(pattern->elem, actual->elem, s, vars);
            case TypeKind::pointer:
                return pattern->is_const == actual->is_const && unify(pattern->elem, actual->elem, s, vars);
            case TypeKind::array:
                if (pattern->size) {
                    // `[T; N]` binds `N` to the array's length (CLX-323).
                    Type* n = actual->size ? actual->size : T.length_of(actual->length);
                    if (contains(vars, pattern->size)) {
                        auto it = s.find(pattern->size);
                        if (it == s.end()) s.emplace(pattern->size, n);
                        else if (it->second != n) return false;
                    } else if (pattern->size != n) {
                        return false;
                    }
                    return unify(pattern->elem, actual->elem, s, vars);
                }
                return !actual->size && pattern->length == actual->length && unify(pattern->elem, actual->elem, s, vars);
            case TypeKind::tuple:
                if (pattern->elems.size() != actual->elems.size()) return false;
                for (std::size_t i = 0; i < pattern->elems.size(); i++) {
                    if (!unify(pattern->elems[i], actual->elems[i], s, vars)) return false;
                }
                return true;
            case TypeKind::fn_:
                if (pattern->elems.size() != actual->elems.size() || pattern->unsafe_fn != actual->unsafe_fn ||
                    pattern->c_abi != actual->c_abi) {
                    return false;
                }
                for (std::size_t i = 0; i < pattern->elems.size(); i++) {
                    if (pattern->modes[i] != actual->modes[i] || !unify(pattern->elems[i], actual->elems[i], s, vars)) return false;
                }
                return unify(pattern->elem, actual->elem, s, vars);
            case TypeKind::struct_: case TypeKind::enum_:
                if (pattern->generic != actual->generic) return false;
                for (std::size_t i = 0; i < pattern->args.size(); i++) {
                    if (!unify(pattern->args[i], actual->args[i], s, vars)) return false;
                }
                return true;
            case TypeKind::dyn:
                if (iface_root(pattern->item) != iface_root(actual->item)) return false;
                for (std::size_t i = 0; i < pattern->item->type_args.size(); i++) {
                    if (!unify(pattern->item->type_args[i], actual->item->type_args[i], s, vars)) return false;
                }
                return true;
            default: return pattern == actual;
        }
    }

    // `Pair<i32, str>` as written: the instance, after checking the arguments.
    // A generic argument written for the parameter `p`: a type, or for a length parameter, a
    // length (CLX-324), which is a number, a constant, or a length parameter of the code it's in:
    // `Grid<8>`, `Grid<SIZE>`, `Grid<W>`.
    Type* resolve_arg(TypeExpr* a, Type* p) {
        if (!p->length_param) {
            if (a->kind == TypeExprKind::length) {
                error(a->span, q(p->name) + " is a type, so it takes a type, not the length " + q(span_source(a->span)));
                return T.error;
            }
            return resolve_type(a);
        }
        Expr* e = a->length;
        if (a->kind == TypeExprKind::named && a->args.empty()) {
            if (a->path.parts.size() == 1) {
                Type* n = env_type(a->path.parts[0]);
                if (n && (n->length_param || n->kind == TypeKind::length)) return n;
                Item* it = n ? nullptr : find_item(a->path.parts[0]);
                if (n || primitive_name(a->path.parts[0]) || (it && (is_type_item(it) || it->kind == ItemKind::interface))) {
                    error(a->span, q(p->name) + " is a length, a `usize`, so it takes a number or a constant, as in " +
                                       q("<8>") + ", not the type " + q(span_source(a->span)));
                    return T.error;
                }
            }
            e = ctx_.arena.make<Expr>();
            e->kind = ExprKind::name;
            e->path = a->path;
            e->span = a->span;
        } else if (a->kind != TypeExprKind::length) {
            error(a->span, q(p->name) + " is a length, a `usize`, so it takes a number or a constant, as in " + q("<8>") +
                               ", not a type");
            return T.error;
        }
        Type* t = check(e, T.usize);
        if (is_bad(t)) return T.error;
        if (!e->has_bits) {
            error(a->span, q(p->name) + " is a length, which must be a constant");
            return T.error;
        }
        if (e->const_bits == 0) {
            error(a->span, q(p->name) + " is an array's length, and an array holds at least one element");
            return T.error;
        }
        return T.length_of(e->const_bits);
    }

    // `f<...>`: binds the function's own parameters to the arguments written, in `s`. They're all
    // of them in order, types and lengths, as in `zeros<i32, 8>()` (CLX-324), or only the types,
    // whose lengths then come from the arrays (CLX-323).
    enum class Written : std::uint8_t { ok, wrong_count, bad };
    Written bind_written(const Item* f, std::string_view name, Slice<TypeExpr*> written, Subst& s) {
        const Slice<Type*>& vars = f->type_params;
        std::size_t own = f->generics.size();
        std::vector<Type*> all(vars.end() - own, vars.end());
        std::vector<Type*> typed;
        for (Type* p : all) {
            if (!p->length_param) typed.push_back(p);
        }
        const std::vector<Type*>* given = written.size() == all.size() ? &all : written.size() == typed.size() ? &typed : nullptr;
        if (!own) {
            error(written[0]->span, q(name) + " isn't generic");
            return Written::wrong_count;
        }
        if (!given) {
            auto count = [](std::size_t k, const char* one, const char* many) {
                return std::to_string(k) + " " + (k == 1 ? one : many);
            };
            std::string takes = typed.size() == all.size() ? count(all.size(), "type", "types")
                                : typed.empty()            ? count(all.size(), "length", "lengths")
                                : count(all.size(), "generic argument", "generic arguments") + ", its types and lengths, or " +
                                          count(typed.size(), "type", "types") + ", whose lengths come from its arrays";
            error(written[0]->span, q(name) + " takes " + takes + ", but " + std::to_string(written.size()) +
                                        (written.size() == 1 ? " was given" : " were given"));
            return Written::wrong_count;
        }
        for (std::size_t k = 0; k < given->size(); k++) {
            Type* a = resolve_arg(written[k], (*given)[k]);
            if (is_bad(a)) return Written::bad;
            s[(*given)[k]] = a;
        }
        return Written::ok;
    }

    Type* generic_type(Item* g, Slice<TypeExpr*> written, Span span) {
        std::vector<Type*> args;
        if (!generic_args(g, written, span, args)) return T.error;
        return instance_type(g, args);
    }

    // The arguments written for a generic type or type alias `g`, checked against its parameters
    // and their bounds, in `args`. False after an error.
    bool generic_args(Item* g, Slice<TypeExpr*> written, Span span, std::vector<Type*>& args) {
        std::size_t n = g->type_params.size();
        if (written.size() != n) {
            // Its types, its lengths (CLX-324), or both, its generic arguments.
            std::size_t lengths = 0;
            for (Type* p : g->type_params) lengths += p->length_param;
            const char* one = !lengths ? "type" : lengths == n ? "length" : "generic argument";
            std::string many = std::string(one) + "s";
            if (written.empty()) {
                error(span, q(text(g->name)) + " is generic; give its " + (n == 1 ? one : many) + ", as in " +
                                q(std::string(text(g->name)) + "<...>"));
            } else {
                error(span, q(text(g->name)) + " takes " + std::to_string(n) + " " + (n == 1 ? one : many) + ", but " +
                                std::to_string(written.size()) + (written.size() == 1 ? " was given" : " were given"));
            }
            for (TypeExpr* a : written) if (a->kind != TypeExprKind::length) resolve_type(a);
            return false;
        }
        bool bad = false;
        for (std::size_t i = 0; i < n; i++) {
            TypeExpr* a = written[i];
            Type* x = resolve_arg(a, g->type_params[i]);
            if (x->kind == TypeKind::unit || x->kind == TypeKind::never) {
                error(a->span, name_of(x) + " can't be a generic argument");
                x = T.error;
            }
            bad = bad || is_bad(x);
            args.push_back(x);
        }
        return !bad && check_bounds(g->type_params, args, span, q(text(g->name)));
    }

    // Whether each argument implements its parameter's bounds. While the impls are still being
    // collected, the check waits until they all are.
    bool check_bounds(const Slice<Type*>& params, const std::vector<Type*>& args, Span span, const std::string& what) {
        if (defer_bounds_) {
            deferred_bounds_.push_back({params, args, span, what});
            return true;
        }
        bool ok = true;
        Subst bound_args;  // a bound can mention the other parameters: `U: From<T>`
        for (Type* p : params) {
            for (Item* b : p->bounds) if (!b->type_args.empty()) bound_args = binding(params, args);
        }
        for (std::size_t i = 0; i < params.size() && i < args.size(); i++) {
            // A closure reads what it captures where it is, so it's only ever called (CLX-98).
            if (args[i]->kind == TypeKind::closure &&
                (params[i]->copy_bound || params[i]->equal_bound || params[i]->hash_bound || params[i]->java_hash_bound ||
                 params[i]->order_bound || params[i]->send_bound || params[i]->display_bound || !params[i]->bounds.empty() ||
                 !params[i]->call)) {
                error(span, "a closure can only be called, so it can't be " + q(params[i]->name) + " in " + what +
                                (params[i]->call ? "" : ", which has no `Fn` bound"));
                ok = false;
                continue;
            }
            if (params[i]->call && !is_bad(args[i])) {
                Type* want = subst(params[i]->call, binding(params, args));
                Type* got = args[i]->kind == TypeKind::closure ? args[i]->call
                            : args[i]->kind == TypeKind::fn_   ? args[i]
                            : args[i]->kind == TypeKind::param ? args[i]->call
                                                               : nullptr;
                if (!got) {
                    error(span, q(params[i]->name) + " is called as " + q(callable_text(want)) + ", so " + what +
                                    " needs a closure or a function for it, not " + a_type(args[i]));
                    ok = false;
                    continue;
                }
                if (got != want) {
                    error(span, q(params[i]->name) + " is called as " + q(callable_text(want, params[i]->call_mut)) +
                                    ", but this is called as " + q(callable_text(got)));
                    ok = false;
                    continue;
                }
                // An `Fn` closure only reads what it captures, so it may be called on many threads at
                // once; one that changes what it captures can't be given for it (CLX-161).
                if (!params[i]->call_mut && (args[i]->kind == TypeKind::closure || args[i]->kind == TypeKind::param) &&
                    args[i]->call_mut) {
                    error(span, q(params[i]->name) + " is an `Fn` bound, whose closures only read what they capture, so " + what +
                                    " can't be given one that's `FnMut`, which can change what it captures");
                    ok = false;
                    continue;
                }
            }
            if (params[i]->copy_bound && !is_bad(args[i]) && !is_copy(args[i])) {
                error(span, name_of(args[i]) + " isn't `Copy`, which " + what + " needs for " + q(params[i]->name));
                ok = false;
            }
            if (params[i]->equal_bound && !is_bad(args[i]) && !equatable(args[i])) {
                error(span, name_of(args[i]) + " can't be compared with `==`, which " + what + " needs for " +
                                q(params[i]->name) + lacking(args[i], false));
                ok = false;
            }
            if (params[i]->hash_bound && !is_bad(args[i]) && !hashable(args[i])) {
                error(span, name_of(args[i]) + " has no `Hash`, which " + what + " needs for " + q(params[i]->name) +
                                lacking(args[i], p_hash));
                ok = false;
            }
            if (params[i]->java_hash_bound && !is_bad(args[i]) && !java_hashable(args[i])) {
                error(span, name_of(args[i]) + " has no `JavaHash`, which " + what + " needs for " + q(params[i]->name) +
                                lacking(args[i], p_java_hash));
                ok = false;
            }
            if (params[i]->order_bound && !is_bad(args[i]) && !orderable(args[i])) {
                error(span, name_of(args[i]) + " can't be compared with `<`, which " + what + " needs for " + q(params[i]->name) +
                                lacking(args[i], p_order));
                ok = false;
            }
            if (params[i]->send_bound && !is_bad(args[i]) && !is_send(args[i])) {
                error(span, name_of(args[i]) + " isn't `Send`, which " + what + " needs for " + q(params[i]->name) +
                                (args[i]->kind == TypeKind::param ? "; give " + q(args[i]->name) + " the bound `Send`" : ""));
                ok = false;
            }
            if (params[i]->display_bound && !is_bad(args[i]) && !printable(args[i])) {
                error(span, name_of(args[i]) + " can't be shown in a string, which " + what + " needs for " +
                                q(params[i]->name) + lacking(args[i], true));
                ok = false;
            }
            for (Item* b : params[i]->bounds) {
                Item* want = subst_iface(b, bound_args);
                if (satisfies(args[i], want)) continue;
                // An interface's own function, called on a type: `AppError.from(e)`.
                if (params[i] == iface_root(b)->type_params[0]) {
                    error(span, name_of(args[i]) + " doesn't implement " + q(iface_text(want)));
                } else {
                    error(span, name_of(args[i]) + " doesn't implement " + q(iface_text(want)) + ", which " + what +
                                    " needs for " + q(params[i]->name));
                }
                ok = false;
            }
        }
        return ok;
    }

    bool bounds_hold(const Slice<Type*>& params, const Subst& s) {
        for (Type* p : params) {
            auto it = s.find(p);
            if (it == s.end()) return false;
            if (p->copy_bound && !is_copy(it->second)) return false;
            if (p->equal_bound && !equatable(it->second)) return false;
            if (p->display_bound && !printable(it->second)) return false;
            if (p->hash_bound && !hashable(it->second)) return false;
            if (p->order_bound && !orderable(it->second)) return false;
            if (p->java_hash_bound && !java_hashable(it->second)) return false;
            if (p->send_bound && !is_send(it->second)) return false;
            for (Item* b : p->bounds) {
                if (!satisfies(it->second, subst_iface(b, s))) return false;
            }
        }
        return true;
    }

    static const void* head(const Type* t) {
        if (t->generic) return t->generic;
        if (t->item) return t->item;
        // Every list is one head, so `impl<T: X> X for List<T>` is found for a `List<Player>`.
        static const char list_head = 0;
        if (t->kind == TypeKind::list) return &list_head;
        // And every array, so `impl<const N: usize> X for [i32; N]` is found for an `[i32; 3]`
        // (CLX-324).
        static const char array_head = 0;
        if (t->kind == TypeKind::array) return &array_head;
        return t;
    }

    // Whether the impl `info` is of `want` for `t`, binding the impl's parameters in `s`.
    bool impl_matches(const ImplInfo* info, Type* t, const Item* want, Subst& s) {
        if (!info->iface || iface_root(info->iface) != iface_root(want)) return false;
        if (!unify(info->self, t, s, info->impl->type_params)) return false;
        for (std::size_t k = 0; k < want->type_args.size() && k < info->iface->type_args.size(); k++) {
            if (!unify(info->iface->type_args[k], want->type_args[k], s, info->impl->type_params)) return false;
        }
        return true;
    }

    bool satisfies(Type* t, Item* iface) {
        if (is_bad(t)) return true;
        if (t->kind == TypeKind::param) {
            for (Item* b : t->bounds) if (b == iface) return true;
            return false;
        }
        // Numbers have the operators with themselves, so generic code bound by `Add<T>` takes them,
        // and its `+` is the number's own (CLX-143). `Neg` is for signed integers and floats.
        if (int k = operator_of(iface); k >= 0 && is_numeric(t)) {
            if (k == operator_index(Op::neg)) return is_float(t) || t->is_signed;
            return !iface->type_args.empty() && iface->type_args[0] == t;
        }
        auto it = impls_by_head_.find(head(t));
        if (it == impls_by_head_.end()) return false;
        for (ImplInfo* info : it->second) {
            Subst s;
            if (impl_matches(info, t, iface, s) && bounds_hold(info->impl->type_params, s)) {
                mark_used(info->used);
                return true;
            }
        }
        return false;
    }

    Item* interface_member(const Item* iface, Name n) const {
        for (Item* m : iface->members) {
            if (m->name == n && (m->kind == ItemKind::fn || m->kind == ItemKind::const_)) return m;
        }
        return nullptr;
    }

    // The function or constant `name` on type `t`: from the bounds of a parameter, or from an impl
    // block, with the type's own blocks before its interfaces'. A generic type written without its
    // arguments, `Pair.make(...)`, matches any of its impls, and the call works out the arguments.
    Member lookup(Type* t, Name n, Item* only = nullptr) {
        Member m;
        if (is_bad(t)) return m;
        auto take = [&](Item* x, Subst s, Item* iface) {
            if (m.fn || m.konst) {
                // Two impls of one generic interface, such as `From<IoError>` and `From<ParseError>`:
                // the call's arguments choose, through the interface's own function (D103).
                if (iface && m.iface && m.fn && x->kind == ItemKind::fn && iface_root(iface) == iface_root(m.iface) &&
                    !iface->type_args.empty()) {
                    Item* g = iface_root(iface);
                    m.fn = interface_member(g, n);
                    m.s = Subst{{g->type_params[0], t}};
                    m.iface = g;
                    return;
                }
                m.ambiguous = true;
                return;
            }
            (x->kind == ItemKind::fn ? m.fn : m.konst) = x;
            m.s = std::move(s);
            m.iface = iface;
        };
        if (t->kind == TypeKind::param) {
            for (Item* b : t->bounds) {
                if (only && iface_root(b) != iface_root(only)) continue;
                if (Item* x = interface_member(b, n)) take(x, iface_subst(b, t), b);
            }
            return m;
        }
        auto found = impls_by_head_.find(head(t));
        if (found == impls_by_head_.end()) return m;
        bool identity = is_identity(t);
        for (ImplInfo* info : found->second) {
            if (info->iface || only) continue;
            auto f = info->members.find(n);
            if (f == info->members.end()) continue;
            Subst s;
            if (!identity && !(info->impl->type_params.empty() && info->self == t)) {
                if (!unify(info->self, t, s, info->impl->type_params) || !bounds_hold(info->impl->type_params, s)) {
                    continue;
                }
            }
            mark_used(info->used);
            take(f->second, std::move(s), nullptr);
        }
        if (m.fn || m.konst || identity) return m;
        // Of several impls of one generic interface, a bound's types say which.
        Item* want = bound_with_types(only);
        for (ImplInfo* info : found->second) {
            if (!info->iface || (only && iface_root(info->iface) != iface_root(only)) || !visible(iface_root(info->iface))) continue;
            // Check whether this impl or interface even defines `n` before unifying and checking bounds.
            Item* x = nullptr;
            bool is_default = false;
            if (auto f = info->members.find(n); f != info->members.end()) {
                x = f->second;
            } else if (Item* d = interface_member(info->iface, n); d && d->kind == ItemKind::fn && d->body) {
                x = d;  // the interface's default, for this `Self`
                is_default = true;
            }
            if (!x) continue;
            Subst s;
            if (!(info->impl->type_params.empty() && info->self == t)) {
                if (!unify(info->self, t, s, info->impl->type_params) || !bounds_hold(info->impl->type_params, s)) continue;
            }
            if (Subst w; want && !impl_matches(info, t, want, w)) continue;
            if (is_default) s = iface_subst(subst_iface(info->iface, s), t);
            mark_used(info->used);
            take(x, std::move(s), info->iface);
        }
        return m;
    }

    // How many type nodes `t` is made of (as a tree, memoized over interned `Type*` nodes so
    // alias-built DAGs stay linear in distinct types), saturating at `kMaxTypeCount`.
    static constexpr std::uint64_t kMaxTypeCount = std::uint64_t{1} << 50;

    static std::uint64_t type_count(const Type* t, std::unordered_map<const Type*, std::uint64_t>& memo) {
        if (!t) return 0;
        if (auto it = memo.find(t); it != memo.end()) return it->second;
        std::uint64_t n = 1;
        auto add = [&](const Type* x) {
            std::uint64_t c = type_count(x, memo);
            n = c >= kMaxTypeCount - n ? kMaxTypeCount : n + c;
        };
        switch (t->kind) {
            case TypeKind::struct_: case TypeKind::enum_:
                for (Type* a : t->args) add(a);
                break;
            case TypeKind::optional: case TypeKind::array: case TypeKind::list: case TypeKind::deque:
            case TypeKind::slot_map: case TypeKind::handle: case TypeKind::sender: case TypeKind::receiver:
            case TypeKind::set: case TypeKind::pointer:
                add(t->elem);
                break;
            case TypeKind::map:
                add(t->key);
                add(t->elem);
                break;
            case TypeKind::tuple:
                for (Type* e : t->elems) add(e);
                break;
            case TypeKind::fn_:
                for (Type* e : t->elems) add(e);
                add(t->elem);
                break;
            case TypeKind::closure:
                add(t->call);
                break;
            case TypeKind::dyn:
                for (Type* a : t->item->type_args) add(a);
                break;
            case TypeKind::param:
                if (t->assoc_base) {
                    add(t->assoc_base);
                    if (t->item) {
                        for (Type* a : t->item->type_args) add(a);
                    }
                }
                break;
            default: break;
        }
        memo.emplace(t, n);
        return n;
    }

    // Whether `t` mentions an unresolved associated-type projection (`T.Item`), whose concrete
    // chain may still terminate once `T` is a real type.
    static bool has_projection(const Type* t, std::unordered_set<const Type*>& seen) {
        if (!t || !t->open || !seen.insert(t).second) return false;
        switch (t->kind) {
            case TypeKind::param:
                return t->assoc_base != nullptr;
            case TypeKind::struct_: case TypeKind::enum_:
                for (Type* a : t->args) if (has_projection(a, seen)) return true;
                return false;
            case TypeKind::optional: case TypeKind::array: case TypeKind::list: case TypeKind::deque:
            case TypeKind::slot_map: case TypeKind::handle: case TypeKind::sender: case TypeKind::receiver:
            case TypeKind::set: case TypeKind::pointer:
                return has_projection(t->elem, seen);
            case TypeKind::map:
                return has_projection(t->key, seen) || has_projection(t->elem, seen);
            case TypeKind::tuple:
                for (Type* e : t->elems) if (has_projection(e, seen)) return true;
                return false;
            case TypeKind::fn_:
                for (Type* e : t->elems) if (has_projection(e, seen)) return true;
                return has_projection(t->elem, seen);
            case TypeKind::closure:
                return has_projection(t->call, seen);
            case TypeKind::dyn:
                for (Type* a : t->item->type_args) if (has_projection(a, seen)) return true;
                return false;
            default: return false;
        }
    }

    template <typename Range>
    static bool args_have_projection(const Range& args) {
        for (const Type* a : args) {
            if (!a->open) continue;
            std::unordered_set<const Type*> seen;
            for (const Type* x : args) {
                if (has_projection(x, seen)) return true;
            }
            return false;
        }
        return false;
    }

    // Whether asking for `g<args>` while filling instances of `g` is growing without end.
    // Tracks the largest argument size across active frames of `g` on `filling_` and counts each
    // new strict maximum (`growths`). A non-recursive use (`count == 0`), a bounded-size chain
    // (`growths == 0`, such as a finite Peano chain `N70 -> ... -> N0`), or a single jump to a
    // large fixed type (`growths == 1`, such as `Jump<P8192<U>, i32>` or `S2 -> S1 -> Big`) all
    // pass. Past that, `g` stops once it has grown 64 times (catching linear growth such as
    // `S<S<T>>`, `dyn I<T>` or `unsafe fn(*T)`), or once it has grown at least twice and this
    // step adds more than 64 nodes (stopping doubling types such as `S<(T, T)>` or `S<P128<T>>`
    // before they get too big to build). `count >= 1024` is a stack safety cap.
    bool endless_type_instance(const Item* g, const std::vector<Type*>& args) const {
        std::uint32_t count = 0;
        for (const Type* active : filling_) {
            if (active->generic == g) count++;
        }
        if (count == 0) return false;
        if (count >= 1024) return true;
        std::unordered_map<const Type*, std::uint64_t> memo;
        auto max_size = [&](const auto& xs) {
            std::uint64_t m = 0;
            for (const Type* x : xs) m = std::max(m, type_count(x, memo));
            return m;
        };
        std::uint64_t max_so_far = 0;
        std::uint32_t growths = 0;
        bool first = true;
        for (const Type* active : filling_) {
            if (active->generic != g) continue;
            std::uint64_t sz = max_size(active->args);
            if (first) {
                max_so_far = sz;
                first = false;
            } else if (sz > max_so_far) {
                max_so_far = sz;
                growths++;
            }
        }
        std::uint64_t cur = max_size(args);
        if (cur <= max_so_far) return false;
        growths++;
        if (growths >= 64) return true;
        return growths >= 2 && (cur == kMaxTypeCount || cur - max_so_far > 64);
    }

    // Fills a lazy open-projection instance's fields or variants on demand, synchronized under
    // `S_.type_inst_mu` when checking in parallel.
    void ensure_filled(const Type* t) {
        if (!t || !t->generic || !t->open) return;
        std::unique_lock<std::recursive_mutex> lock(S_.type_inst_mu, std::defer_lock);
        if (S_.parallel) lock.lock();
        if (t->item->resolved || !t->generic->resolved) return;
        fill_instance(const_cast<Type*>(t));
    }

    bool is_filled(const Type* t) const {
        if (!t || !t->generic || !t->open) return true;
        std::unique_lock<std::recursive_mutex> lock(S_.type_inst_mu, std::defer_lock);
        if (S_.parallel) lock.lock();
        return t->item->resolved;
    }

    // Fills up to one lazy open-projection layer per generic type on the active walk path (caller
    // holds `S_.type_inst_mu` when `S_.parallel`), so `is_copy`, `is_send` and `handle_inside`
    // see substituted `T.Item` fields without expanding an open chain forever.
    void ensure_filled_shallow(const Type* t, std::unordered_set<const Type*>& seen,
                               std::vector<const Item*>& active_generics) {
        if (!t || !t->open || !seen.insert(t).second) return;
        switch (t->kind) {
            case TypeKind::array: case TypeKind::optional: case TypeKind::list: case TypeKind::deque:
            case TypeKind::set: case TypeKind::slot_map:
                ensure_filled_shallow(t->elem, seen, active_generics);
                return;
            case TypeKind::map:
                ensure_filled_shallow(t->key, seen, active_generics);
                ensure_filled_shallow(t->elem, seen, active_generics);
                return;
            case TypeKind::tuple:
                for (const Type* e : t->elems) ensure_filled_shallow(e, seen, active_generics);
                return;
            case TypeKind::struct_:
            case TypeKind::enum_: {
                bool pushed = false;
                if (t->generic && !t->item->resolved) {
                    if (std::find(active_generics.begin(), active_generics.end(), t->generic) != active_generics.end()) return;
                    if (t->generic->resolved) fill_instance(const_cast<Type*>(t));
                    active_generics.push_back(t->generic);
                    pushed = true;
                }
                struct Pop { std::vector<const Item*>& v; bool on; ~Pop() { if (on) v.pop_back(); } } pop{active_generics, pushed};
                if (t->kind == TypeKind::struct_) {
                    for (const FieldDecl& f : t->item->fields) {
                        if (f.resolved) ensure_filled_shallow(f.resolved, seen, active_generics);
                    }
                } else {
                    for (const VariantDecl& v : t->item->variants) {
                        for (const Type* x : v.types) ensure_filled_shallow(x, seen, active_generics);
                    }
                }
                return;
            }
            default: return;
        }
    }

    bool is_copy(const Type* t) {
        if (!t || !t->open) return calx::is_copy(t);
        std::unique_lock<std::recursive_mutex> lock(S_.type_inst_mu, std::defer_lock);
        if (S_.parallel) lock.lock();
        std::unordered_set<const Type*> seen;
        std::vector<const Item*> active_generics;
        ensure_filled_shallow(t, seen, active_generics);
        return calx::is_copy(t);
    }

    bool is_send(const Type* t) {
        if (!t || !t->open) return calx::is_send(t);
        std::unique_lock<std::recursive_mutex> lock(S_.type_inst_mu, std::defer_lock);
        if (S_.parallel) lock.lock();
        std::unordered_set<const Type*> seen;
        std::vector<const Item*> active_generics;
        ensure_filled_shallow(t, seen, active_generics);
        return calx::is_send(t);
    }

    std::string mangle(const Type* t) const {
        switch (t->kind) {
            case TypeKind::struct_: case TypeKind::enum_: {
                const Item* it = t->generic ? t->generic : t->item;
                std::string s(text(it->name));
                for (Type* a : t->args) s += "_" + mangle(a);
                return s;
            }
            case TypeKind::unit: return "unit";
            case TypeKind::optional: return mangle(t->elem) + "_opt";
            case TypeKind::array:
                return mangle(t->elem) + "_arr" + (t->size ? std::string(t->size->name) : std::to_string(t->length));
            case TypeKind::length: return "n" + std::to_string(t->length);
            case TypeKind::list: return mangle(t->elem) + (t->heap ? "_heap" : t->shared ? "_shared" : t->boxed ? "_box" : t->arena_list ? "_alist" : "_list");
            case TypeKind::deque: return mangle(t->elem) + "_deque";
            case TypeKind::slot_map: return mangle(t->elem) + "_slots";
            case TypeKind::handle: return mangle(t->elem) + "_handle";
            case TypeKind::sender: return mangle(t->elem) + "_sender";
            case TypeKind::receiver: return mangle(t->elem) + "_receiver";
            case TypeKind::map: return mangle(t->key) + "_" + mangle(t->elem) + table_suffix(t) + "map";
            case TypeKind::set: return mangle(t->elem) + table_suffix(t) + "set";
            case TypeKind::tuple: {
                std::string s = "tup";
                for (Type* e : t->elems) s += "_" + mangle(e);
                return s;
            }
            case TypeKind::fn_: {
                static const char* const mode[] = {"", "mut_", "own_"};
                std::string s = t->c_abi ? "cfn" : t->unsafe_fn ? "ufn" : "fn";
                for (std::size_t i = 0; i < t->elems.size(); i++) s += std::string("_") + mode[t->modes[i]] + mangle(t->elems[i]);
                return s + "_to_" + mangle(t->elem);
            }
            case TypeKind::closure: {
                // Its function's name, which says where it's written, without the module's prefix.
                std::string n(t->item->c_name);
                std::string prefix = std::string(t->item->module->prefix) + "__";
                return n.compare(0, prefix.size(), prefix) == 0 ? n.substr(prefix.size()) : n;
            }
            case TypeKind::dyn: return "dyn_" + iface_mangle(t->item);
            default: return std::string(t->name);
        }
    }

    // What a type is, all of it: `mangle` leaves out which module a name is from, so two types can
    // have the same one there, and never here.
    void spell(const Type* t, std::string& s) const {
        auto inner = [&](const char* kind, const Type* e) {
            s += kind;
            s += '<';
            spell(e, s);
            s += '>';
        };
        auto named = [&](const Item* g, const Slice<Type*>& args) {
            if (g->module) s += g->module->prefix;
            s += "::";
            s += text(g->name);
            for (const Type* a : args) inner("", a);
        };
        switch (t->kind) {
            case TypeKind::struct_: case TypeKind::enum_: named(t->generic ? t->generic : t->item, t->args); return;
            case TypeKind::dyn:
                s += "dyn ";
                named(iface_root(t->item), t->item->type_args);
                return;
            case TypeKind::closure:
                s += "closure ";
                s += t->item->c_name;
                return;
            case TypeKind::optional: inner("optional", t->elem); return;
            case TypeKind::array:
                inner("array", t->elem);
                s += t->size ? std::string(t->size->name) : std::to_string(t->length);
                return;
            case TypeKind::length: s += std::to_string(t->length); return;
            case TypeKind::list: inner(t->heap ? "heap" : t->shared ? "shared" : t->boxed ? "box" : t->arena_list ? "arena_list" : "list", t->elem); return;
            case TypeKind::deque: inner("deque", t->elem); return;
            case TypeKind::slot_map: inner("slot_map", t->elem); return;
            case TypeKind::handle: inner("handle", t->elem); return;
            case TypeKind::sender: inner("sender", t->elem); return;
            case TypeKind::receiver: inner("receiver", t->elem); return;
            case TypeKind::pointer: inner(t->is_const ? "const_ptr" : "ptr", t->elem); return;
            case TypeKind::map:
                inner(("map" + std::to_string(static_cast<int>(t->table))).c_str(), t->key);
                inner("", t->elem);
                return;
            case TypeKind::set: inner(("set" + std::to_string(static_cast<int>(t->table))).c_str(), t->elem); return;
            case TypeKind::tuple:
                s += "tuple";
                for (const Type* e : t->elems) inner("", e);
                return;
            case TypeKind::fn_:
                s += t->c_abi ? "c_fn" : t->unsafe_fn ? "unsafe_fn" : "fn";
                for (std::size_t i = 0; i < t->elems.size(); i++) inner(std::to_string(t->modes[i]).c_str(), t->elems[i]);
                inner("to", t->elem);
                return;
            default: s += t->name; return;  // the primitives, text, parameters
        }
    }

    // A type that `mangle` says all of, in one word, so a name made of such ones needs no more.
    static bool plain_name(const Type* t) {
        switch (t->kind) {
            case TypeKind::unit: case TypeKind::bool_: case TypeKind::int_: case TypeKind::char_: case TypeKind::rune:
            case TypeKind::float_: case TypeKind::str: case TypeKind::string: case TypeKind::length: return true;
            default: return false;
        }
    }

    // An instance's name ends with a hash of what it's an instance of and of its arguments, unless
    // the name says it all. A number in the order instances are met would tell two of the same name
    // apart too, but an incremental build only meets those of the modules it checks, and would link
    // a call to an object where the other one has that name.
    std::string hashed(std::string name, std::string_view of, const Slice<Type*>& args) const {
        std::string s(of);
        for (const Type* a : args) {
            s += ", ";
            spell(a, s);
        }
        std::uint64_t h = 14695981039346656037ull;
        for (unsigned char c : s) h = (h ^ c) * 1099511628211ull;
        char buf[20];
        std::snprintf(buf, sizeof buf, "_%016llx", static_cast<unsigned long long>(h));
        return std::move(name) + buf;
    }

    std::string_view type_instance_c_name(const Type* t) {
        const Item* g = t->generic;
        std::string s = mangle(t);
        bool plain = text(g->name).find('_') == std::string_view::npos;
        for (const Type* a : t->args) plain = plain && plain_name(a);
        if (!plain) s = hashed(std::move(s), text(g->name), t->args);
        return g->module ? c_name_in(g->module, {s}) : unique_c_name("cx_" + s);
    }

    std::string instance_name(const Item* f) const {
        const Item* o = f->origin ? f->origin : f;
        std::string s = f->impl_type ? std::string(f->impl_type->name) + "." : "";
        s += text(f->name);
        std::size_t own = o->generics.size();
        if (own && f->type_args.size() >= own) {
            s += '<';
            for (std::size_t k = f->type_args.size() - own; k < f->type_args.size(); k++) {
                if (k != f->type_args.size() - own) s += ", ";
                s += f->type_args[k]->name;
            }
            s += '>';
        }
        return s;
    }

    // `T ! E`, what a call to a function that can fail gives back: an instance of a built-in enum
    // whose variants are `ok(T)` and `err(E)`, so patterns, `match` and ownership work as for any
    // enum. `ok` holds nothing when `T` is `()`. A result is never stored: it's handled where the
    // call is, by `try`, `match`, `if let`, `let ... else` or `!` (D91).
    Item* result_item() {
        if (result_item_) return result_item_;
        Item* it = ctx_.arena.make<Item>();
        it->kind = ItemKind::enum_;
        it->name = ctx_.names.intern("Result");
        // Every module can fail, so only the value and error types can be private (CLX-842).
        it->is_pub = true;
        Type* ok = T.make_param("T");
        Type* err = T.make_param("E");
        param_names_[ok] = ctx_.names.intern("T");
        param_names_[err] = ctx_.names.intern("E");
        std::vector<Type*> params{ok, err};
        it->type_params = ctx_.arena.copy(params);
        std::vector<VariantDecl> vs(2);
        std::vector<Type*> a{ok}, b{err};
        vs[0].name = n_ok_;
        vs[0].types = ctx_.arena.copy(a);
        vs[1].name = n_err_;
        vs[1].types = ctx_.arena.copy(b);
        vs[1].tag = 1;
        it->variants = ctx_.arena.copy(vs);
        Type* t = T.make_enum(it, "Result");
        t->has_data = true;
        t->repr = T.u8;
        t->is_result = true;
        it->declared = t;
        it->resolved = true;
        result_item_ = it;
        return it;
    }

    Type* result_of(Type* ok, Type* err) { return instance_type(result_item(), {ok, err}); }
    static Type* ok_type(const Type* t) { return t->args[0]; }
    static Type* err_type(const Type* t) { return t->args[1]; }
    // What a `return` in the function gives back: for one that can fail, the value it has when it
    // doesn't.
    static Type* returns(const Item* f) { return f->result_type->is_result ? ok_type(f->result_type) : f->result_type; }

    // The instance of a generic struct or enum for `args`: a copy of the item whose fields or
    // variants have the arguments' types.
    Type* instance_type(Item* g, const std::vector<Type*>& args) {
        std::unique_lock<std::recursive_mutex> lock(S_.type_inst_mu, std::defer_lock);
        if (S_.parallel) lock.lock();
        Arena& alloc = S_.parallel ? S_.shared_arena : ctx_.arena;
        auto key = std::make_pair(g, args);
        if (auto it = type_instances_.find(key); it != type_instances_.end()) return it->second;
        if (deep_reported_.count(g)) return T.error;
        // A type that grows itself, as `struct S<T> { x: S<S<T>> }` does, makes a new instance
        // for each bigger type, which makes another; stop it while its own instances are on the stack.
        // An open argument holding an unresolved `T.Item` may still terminate once `T` is concrete,
        // so create the instance now and fill its fields lazily when a field or variant is read.
        bool defer_fill = false;
        for (const Type* active : filling_) {
            if (active->generic != g) continue;
            if (args_have_projection(args)) {
                defer_fill = true;
            } else if (endless_type_instance(g, args)) {
                deep_reported_.insert(g);
                ctx_.diags.error(g->name_span, "the instances of " + q(text(g->name)) + " never end: each one needs another, with bigger types");
                return T.error;
            }
            break;
        }
        std::string name = std::string(text(g->name)) + "<";
        for (std::size_t i = 0; i < args.size(); i++) {
            if (i) name += ", ";
            name += args[i]->name;
        }
        name += ">";
        if (g == result_item_) {
            name = (args[0]->kind == TypeKind::unit ? std::string("()") : std::string(args[0]->name)) + " ! " +
                   std::string(args[1]->name);
        }
        std::string_view nm = alloc.copy(name);
        Type* t = g->kind == ItemKind::struct_ ? T.make_struct(nullptr, nm) : T.make_enum(nullptr, nm);
        Item* it = alloc.make<Item>(*g);
        it->origin = g;
        it->type_args = alloc.copy(args);
        it->type_params = {};
        it->declared = t;
        it->drop_fn = nullptr;  // `make_drops` gives it its own
        it->instance_depth = fn_ ? fn_->instance_depth : 0;
        it->resolved = it->resolving = false;
        t->item = it;
        t->generic = g;
        t->args = it->type_args;
        t->is_result = g == result_item_;
        for (Type* a : args) {
            t->open = t->open || a->open;
            t->has_pointer = t->has_pointer || a->has_pointer;
            t->scoped = t->scoped || a->scoped;
        }
        if (S_.parallel) {
            it->c_name = {};  // assigned deterministically at the wave barrier
            S_.wave_new_types.push_back(t);
        } else {
            it->c_name = type_instance_c_name(t);
        }
        type_instances_.emplace(key, t);
        instances_.push_back(t);
        if (!g->resolved && !g->resolving) {
            if (g->kind == ItemKind::struct_) resolve_fields(g);
            else resolve_enum(g);
        }
        if (g->resolved) {
            if (g->kind == ItemKind::enum_) {
                t->has_data = g->declared->has_data;
                t->repr = g->declared->repr;
            }
            if (!defer_fill) fill_instance(t);
        } else {
            unfilled_[g].push_back(t);
        }
        return t;
    }

    void fill_instance(Type* t) {
        filling_.push_back(t);
        struct Pop { std::vector<Type*>& v; ~Pop() { v.pop_back(); } } pop{filling_};
        Arena& alloc = S_.parallel ? S_.shared_arena : ctx_.arena;
        Item* g = t->generic;
        Item* it = t->item;
        std::vector<Type*> args(t->args.begin(), t->args.end());
        Subst s = binding(g->type_params, args);
        auto fields = [&](Slice<FieldDecl> from) {
            std::vector<FieldDecl> fs(from.begin(), from.end());
            for (FieldDecl& f : fs) {
                f.resolved = f.resolved ? subst(f.resolved, s) : T.error;
                // A default can have the parameters' types, as `none` for a `T?`, or mention them,
                // as `T.sides`, so a real instance checks its own copy.
                if (f.default_value && !t->open) f.default_value = clone(f.default_value, alloc);
            }
            return Slice<FieldDecl>(alloc.copy(fs));
        };
        if (g->kind == ItemKind::struct_) {
            it->fields = fields(g->fields);
            if (!t->open) {
                if (defaults_ready_) check_instance_defaults(t);
                else pending_defaults_.push_back(t);
            }
        } else {
            std::vector<VariantDecl> vs(g->variants.begin(), g->variants.end());
            for (VariantDecl& v : vs) {
                std::vector<Type*> ts;
                for (Type* x : v.types) ts.push_back(subst(x, s));
                v.types = alloc.copy(ts);
                v.fields = fields(v.fields);
            }
            // `ok` holds nothing when the function returns nothing.
            if (g == result_item_ && vs[0].types.size() == 1 && vs[0].types[0]->kind == TypeKind::unit) vs[0].types = {};
            it->variants = alloc.copy(vs);
            t->has_data = g->declared->has_data;
            t->repr = g->declared->repr;
        }
        it->resolved = true;
    }

    void fill_unfilled(Item* g) {
        auto it = unfilled_.find(g);
        if (it == unfilled_.end()) return;
        std::vector<Type*> ts = std::move(it->second);
        unfilled_.erase(it);
        bool pushed = g->declared && g->declared->generic == g;
        if (pushed) filling_.push_back(g->declared);
        struct Pop { std::vector<Type*>& v; bool on; ~Pop() { if (on) v.pop_back(); } } pop{filling_, pushed};
        for (Type* t : ts) {
            if (g->kind == ItemKind::enum_) {
                t->has_data = g->declared->has_data;
                t->repr = g->declared->repr;
            }
            if (t->open && args_have_projection(t->args)) continue;
            fill_instance(t);
        }
    }

    // Substitutes `f`'s already-checked parameter and result types into an instance `it`,
    // without touching `f`'s shared `TypeExpr` nodes.
    void subst_signature(Item* it, Item* f, const Subst& s, Arena& alloc, Span& unit_param_span) {
        it->checked_signature = true;
        std::vector<Param> ps(f->params.begin(), f->params.end());
        for (std::size_t i = 0; i < ps.size(); i++) {
            Param& p = ps[i];
            Type* ft = f->params[i].local ? f->params[i].local->type : T.error;
            Type* t = subst(ft, s);
            if (t->kind == TypeKind::unit && p.type && unit_param_span.file == 0) unit_param_span = p.type->span;
            if (i == 0 && it->impl_type && t == it->impl_type) it->is_method = true;
            auto* l = alloc.make<Local>();
            l->name = p.name;
            l->type = t;
            l->span = p.span;
            l->is_param = true;
            l->mode = p.mode;
            l->is_view = p.mode == ParamMode::mut || (p.mode == ParamMode::read && is_view_type(t));
            p.local = l;
        }
        it->params = alloc.copy(ps);
        it->result_type = f->result_type ? subst(f->result_type, s) : T.unit;
    }

    // The instance of a generic function for `args`, in `type_params` order: a copy of its body,
    // checked once the bodies written in the module are.
    Item* instance_fn(Item* f, const std::vector<Type*>& args, Span site) {
        if (S_.parallel) {
            {
                std::lock_guard<std::mutex> lock(S_.fn_inst_mu);
                auto key = std::make_pair(f, args);
                if (auto it = fn_instances_.find(key); it != fn_instances_.end()) {
                    auto ci = S_.fn_inst_caller.find(it->second);
                    if (ci != S_.fn_inst_caller.end() && current_fn_idx_ < ci->second) {
                        ci->second = current_fn_idx_;
                        it->second->instance_site = site;
                    }
                    return it->second;
                }
            }
            std::uint32_t depth = (fn_ ? fn_->instance_depth : 0) + 1;
            if (depth > 64) {
                ctx_.diags.error(site, "the instances of " + q(text(f->name)) + " never end: each one needs another, with bigger types");
                return nullptr;
            }
            // std.memory's `Global` (9, 10) only moves its value's bytes, so it can hold a pointer (CLX-738).
            for (Type* a : args) {
                if (a->has_pointer && f->isolate < 9) {
                    error(site, q(text(f->name)) + " is generic, and a generic parameter can't be a pointer yet");
                    return nullptr;
                }
                if (a->scoped) {
                    error(site, q(text(f->name)) + " is generic, and a generic parameter can't be " + name_of(a) +
                                    ", since generic code could keep or copy it past its arena's reset");
                    return nullptr;
                }
            }
            Span unit_param_span{};
            Item* it = nullptr;
            {
                std::lock_guard<std::mutex> lock(S_.fn_inst_mu);
                auto key = std::make_pair(f, args);
                if (auto found = fn_instances_.find(key); found != fn_instances_.end()) {
                    auto ci = S_.fn_inst_caller.find(found->second);
                    if (ci != S_.fn_inst_caller.end() && current_fn_idx_ < ci->second) {
                        ci->second = current_fn_idx_;
                        found->second->instance_site = site;
                    }
                    return found->second;
                }
                Arena& alloc = S_.fn_inst_arena;
                it = alloc.make<Item>(*f);
                it->origin = f;
                it->type_args = alloc.copy(args);
                it->type_params = {};
                it->generics = {};
                it->body = nullptr;  // copied when it's checked
                it->checked_signature = false;
                it->is_method = false;
                it->used = true;
                it->instance_site = site;
                it->instance_depth = depth;
                it->c_name = {};  // assigned deterministically at the wave barrier
                Subst s = binding(f->type_params, args);
                it->impl_type = f->impl_type ? subst(f->impl_type, s) : nullptr;
                subst_signature(it, f, s, alloc, unit_param_span);
                fn_instances_.emplace(std::move(key), it);
                S_.fn_inst_caller.emplace(it, current_fn_idx_);
                S_.wave_new_fns.push_back(it);
            }
            if (unit_param_span.file != 0) error(unit_param_span, "a parameter can't be `()`");
            return it;
        }
        auto key = std::make_pair(f, args);
        if (auto it = fn_instances_.find(key); it != fn_instances_.end()) return it->second;
        std::uint32_t depth = (fn_ ? fn_->instance_depth : 0) + 1;
        if (depth > 64) {
            ctx_.diags.error(site, "the instances of " + q(text(f->name)) + " never end: each one needs another, with bigger types");
            return nullptr;
        }
        // std.memory's `Global` (9, 10) only moves its value's bytes, so it can hold a pointer (CLX-738).
        for (Type* a : args) {
            if (a->has_pointer && f->isolate < 9) {
                error(site, q(text(f->name)) + " is generic, and a generic parameter can't be a pointer yet");
                return nullptr;
            }
            if (a->scoped) {
                error(site, q(text(f->name)) + " is generic, and a generic parameter can't be " + name_of(a) +
                                ", since generic code could keep or copy it past its arena's reset");
                return nullptr;
            }
        }
        Item* it = ctx_.arena.make<Item>(*f);
        it->origin = f;
        it->type_args = ctx_.arena.copy(args);
        it->type_params = {};
        it->generics = {};
        it->body = nullptr;  // copied when it's checked
        it->checked_signature = false;
        it->is_method = false;
        it->used = true;
        it->instance_site = site;
        it->instance_depth = depth;
        Subst s = binding(f->type_params, args);
        it->impl_type = f->impl_type ? subst(f->impl_type, s) : nullptr;
        it->c_name = fn_instance_c_name(it);
        fn_instances_.emplace(key, it);
        if (f->checked_signature) {
            Span unit_param_span{};
            subst_signature(it, f, s, ctx_.arena, unit_param_span);
            if (unit_param_span.file != 0) error(unit_param_span, "a parameter can't be `()`");
        } else {
            std::vector<Param> ps(f->params.begin(), f->params.end());
            for (Param& p : ps) {
                p.local = nullptr;
                p.default_value = clone(p.default_value);
            }
            it->params = ctx_.arena.copy(ps);
            check_signature(it);
        }
        pending_fns_.push_back(it);
        return it;
    }

    std::string_view fn_instance_c_name(Item* it) {
        Item* f = it->origin;
        std::vector<Type*> args(it->type_args.begin(), it->type_args.end());
        Subst s = binding(f->type_params, args);
        std::string base;
        if (it->impl_type) {
            base = mangle(it->impl_type) + "__";
            if (Item* i = f->interface_item) {
                // A generic interface's default is generic over the interface's parameters too.
                if (!i->origin && i->type_params.size() > 1 && f->type_params.size() >= i->type_params.size()) {
                    i = iface_instance(i, std::vector<Type*>(args.begin() + 1, args.begin() + i->type_params.size()));
                } else {
                    i = subst_iface(i, s);
                }
                base += iface_mangle(i) + "__";
            }
        }
        base += text(f->name);
        std::size_t own = f->generics.size();
        for (std::size_t k = args.size() - own; k < args.size(); k++) base += "__" + mangle(args[k]);
        // Impls for two types of the same name have functions of the same name too, which `c_name`
        // tells apart.
        bool plain = !it->impl_type && text(f->name).find("__") == std::string_view::npos;
        for (const Type* a : args) plain = plain && plain_name(a);
        if (!plain) base = hashed(std::move(base), f->c_name, it->type_args);
        return c_name_in(f->module, {base});
    }

    // Deep copies of a body, for an instance to check on its own. The checker's results are left
    // out, since the instance gets its own.
    template <typename U, typename Fn>
    Slice<U> clone_slice(const Slice<U>& xs, Arena& a, Fn&& fn) {
        if (xs.empty()) return {};
        U* out = static_cast<U*>(a.allocate(sizeof(U) * xs.size(), alignof(U)));
        for (std::size_t i = 0; i < xs.size(); i++) new (out + i) U(fn(xs[i]));
        return Slice<U>({out, xs.size()});
    }

    TypeExpr* clone(const TypeExpr* t, Arena& a) {
        if (!t) return nullptr;
        TypeExpr* c = a.make<TypeExpr>(*t);
        c->args = clone_slice(t->args, a, [&](TypeExpr* x) { return clone(x, a); });
        c->inner = clone(t->inner, a);
        c->error = clone(t->error, a);
        c->length = clone(t->length, a);
        c->written = nullptr;
        c->via_alias = false;
        return c;
    }

    Block* clone(const Block* b) { return clone(b, ctx_.arena); }
    Block* clone(const Block* b, Arena& a) {
        if (!b) return nullptr;
        Block* c = a.make<Block>(*b);
        c->stmts = clone_slice(b->stmts, a, [&](Stmt* x) { return clone(x, a); });
        c->tail = clone(b->tail, a);
        return c;
    }

    Stmt* clone(const Stmt* s, Arena& a) {
        if (!s) return nullptr;
        Stmt* c = a.make<Stmt>(*s);
        bool reset_for = s->kind == StmtKind::for_ && s->written != nullptr;
        c->pattern = clone(s->pattern, a);
        c->type = clone(s->type, a);
        c->value = reset_for ? clone(s->written, a) : clone(s->value, a);
        c->target = clone(s->target, a);
        c->else_ = clone(s->else_, a);
        c->else_block = clone(s->else_block, a);
        c->cond = clone(s->cond, a);
        c->body = clone(s->body, a);
        c->pool = clone(s->pool, a);
        c->local = nullptr;
        c->let_unwraps = false;
        c->loop_id = 0;
        c->elem_type = nullptr;
        if (reset_for) {
            // The loop as written, which the instance takes apart again: what the definition
            // found, such as the range of `m.range(a..b)`, has the definition's types.
            c->written = nullptr;
            c->text_iter = BMethod::none;
            c->text_sep = nullptr;
            c->range_of = nullptr;
            c->map_values = false;
            c->rev = false;
            c->enumerate = 0;
            c->zip_with = nullptr;
            c->step = nullptr;
            c->item_type = nullptr;
            c->iter_next = nullptr;
            c->captures = {};
        }
        return c;
    }

    Pattern* clone(const Pattern* p, Arena& a) {
        if (!p) return nullptr;
        Pattern* c = a.make<Pattern>(*p);
        c->elems = clone_slice(p->elems, a, [&](Pattern* x) { return clone(x, a); });
        c->fields = clone_slice(p->fields, a, [&](FieldPattern f) {
            f.pattern = clone(f.pattern, a);
            f.index = 0;
            return f;
        });
        c->value = clone(p->value, a);
        c->end = clone(p->end, a);
        c->type = nullptr;
        c->local = nullptr;
        c->variant = 0;
        return c;
    }

    Slice<Expr*> clone(const Slice<Expr*>& xs, Arena& a) {
        return clone_slice(xs, a, [&](Expr* x) { return clone(x, a); });
    }

    Expr* clone(const Expr* e) { return clone(e, ctx_.arena); }
    Expr* clone(const Expr* e, Arena& a) {
        if (!e) return nullptr;
        Expr* c = a.make<Expr>(*e, a);
        // Fast path for common leaf expressions that carry no child AST nodes.
        switch (e->kind) {
            case ExprKind::int_lit: case ExprKind::float_lit: case ExprKind::char_lit:
            case ExprKind::bool_lit: case ExprKind::none_lit: case ExprKind::self:
            case ExprKind::name:
                if (!e->parts->type_args.empty()) {
                    c->add(a).type_args = clone_slice(e->parts->type_args, a, [&](TypeExpr* x) { return clone(x, a); });
                }
                c->type = nullptr;
                c->ref = Ref::none;
                c->local = nullptr;
                c->item = nullptr;
                c->named_type = nullptr;
                c->call = CallKind::none;
                c->builtin = Builtin::none;
                c->conv = Conv::none;
                c->prim = PrimMethod::none;
                c->field_index = 0;
                c->ordered_args = {};
                c->is_const = c->has_bits = false;
                c->const_bits = 0;
                c->is_nan_const = false;
                c->let_unwraps = false;
                return c;
            default: break;
        }
        c->lhs = clone(e->lhs, a);
        c->rhs = clone(e->rhs, a);
        c->callee = clone(e->callee, a);
        c->args = clone_slice(e->args, a, [&](Arg x) {
            x.value = clone(x.value, a);
            return x;
        });
        // `Box(v)` and `Shared(v)`, which `box_call` made a list of one, are calls again, so a
        // generic function's instance checks them as its definition did.
        bool box = e->kind == ExprKind::array_lit && e->callee;
        if (box) c->kind = ExprKind::call;
        c->block = clone(e->block, a);
        c->cond = clone(e->cond, a);
        if (e->parts != &no_parts) {
            const ExprParts& from = *e->parts;
            ExprParts& to = c->add(a);
            if (!from.type_args.empty()) {
                to.type_args = clone_slice(from.type_args, a, [&](TypeExpr* x) { return clone(x, a); });
            }
            to.interpolations = clone(from.interpolations, a);
            to.trailing = clone(from.trailing, a);
            to.fields = clone_slice(from.fields, a, [&](FieldInit f) {
                f.value = clone(f.value, a);
                return f;
            });
            // A struct literal's `elems` are its field values, which the checker fills in again.
            to.elems = box || e->kind == ExprKind::struct_lit ? Slice<Expr*>{} : clone(from.elems, a);
            to.repeat = clone(from.repeat, a);
            to.let_pattern = clone(from.let_pattern, a);
            to.else_ = clone(from.else_, a);
            to.scrutinee = clone(from.scrutinee, a);
            to.arms = clone_slice(from.arms, a, [&](MatchArm x) {
                x.pattern = clone(x.pattern, a);
                x.guard = clone(x.guard, a);
                x.body = clone(x.body, a);
                return x;
            });
            to.params = clone_slice(from.params, a, [&](Param p) {
                p.local = nullptr;
                p.type = clone(p.type, a);
                p.default_value = clone(p.default_value, a);
                return p;
            });
            to.body = clone(from.body, a);
            to.loop_id = 0;
        }
        c->type = nullptr;
        c->ref = Ref::none;
        c->local = nullptr;
        c->item = nullptr;
        c->named_type = nullptr;
        c->call = CallKind::none;
        c->builtin = Builtin::none;
        c->conv = Conv::none;
        c->prim = PrimMethod::none;
        c->field_index = 0;
        c->ordered_args = {};
        c->is_const = c->has_bits = false;
        c->const_bits = 0;
        c->is_nan_const = false;
        c->let_unwraps = false;
        // An operator the checker made a call of goes back to being one, so an instance works it
        // out for its own types: a number's `+` is its own, a struct's calls `Add` (CLX-143).
        if (e->from_operator) {
            c->kind = e->args.empty() ? ExprKind::unary : ExprKind::binary;
            c->lhs = c->callee->lhs;
            c->rhs = e->args.empty() ? nullptr : c->args[0].value;
            c->callee = nullptr;
            c->args = {};
            if (c->parts->only_interface) c->add(a).only_interface = nullptr;
            c->from_operator = false;
        }
        // So does `m.find(k)`, which the checker made an index (CLX-228).
        if (e->map_find) {
            c->kind = ExprKind::call;
            c->lhs = c->rhs = nullptr;
            c->map_find = false;
        }
        return c;
    }

    // --- types ---------------------------------------------------------------------------

    // `extern "C" fn`: a function written in C, called by its C name.
    void collect_extern(Item* it) {
        if (!note_unsafe_use(it->span, "`extern`")) it->used = true;
        if (it->abi != "C") error(it->span, "the only foreign ABI is \"C\"");
        if (!it->generics.empty()) error(it->generics[0].span, "a C function can't be generic");
        if (it->body) error(it->name_span, "an `extern` function is written in C, so it has no body");
        declare_item(it);
        // A `@link_name` one has C names of its own module's, as its types needn't be another
        // declaration's (CLX-737): `link_c_name` declares the C function, and calls go through
        // `c_name`, a pointer to it.
        if (!it->link_name.empty()) {
            it->c_name = c_name({text(it->name)});
            it->link_c_name = unique_c_name(std::string(it->c_name) + "__c");
            externs_.push_back(it);
            return;
        }
        // The C name is the function's own, given to the linker by an asm label, so a Calx
        // declaration never meets a C header's.
        std::string s = "cx_c_" + std::string(text(it->name));
        c_names_.insert(s);
        it->c_name = ctx_.arena.copy(s);
        externs_.push_back(it);
    }

    // Whether C has the type: integers, floats, `bool`, C functions' addresses (CLX-333) and
    // pointers to them or to `@repr(c)` structs.
    static bool c_type(const Type* t) {
        switch (t->kind) {
            case TypeKind::int_: case TypeKind::float_: case TypeKind::bool_: return true;
            case TypeKind::pointer: return c_struct(t->elem) || c_type(t->elem);
            case TypeKind::fn_: return t->c_abi;
            default: return false;
        }
    }

    static bool c_struct(const Type* t) { return t->kind == TypeKind::struct_ && t->item && t->item->repr_c; }

    // What a field of an `@repr(c)` struct can be: a C type, another such struct, or an array of either.
    static bool c_field(const Type* t) {
        return t->kind == TypeKind::array ? !t->size && t->length > 0 && c_field(t->elem) : c_struct(t) || c_type(t);
    }

    // What an error adds about a type C hasn't got: a struct can be made one it has.
    std::string c_type_help(const Type* t) const {
        if (c_struct(t)) return "; pass a pointer to it";
        if (t->kind == TypeKind::struct_ || (t->kind == TypeKind::pointer && t->elem->kind == TypeKind::struct_)) {
            return "; a pointer to a struct marked `@repr(c)` is one";
        }
        return "";
    }

    static constexpr const char* kCTypes = "integers, floats, `bool`, pointers and `extern \"C\" fn` types";

    // CLX-331: `@link("mpv")` or `@link(framework: "Cocoa")`, with `os: "windows"` after it for
    // one system's, on an `extern` block or a C function: the library the program links when it
    // calls one of them.
    void check_link(const Item* it, const Attribute& a) {
        bool c_fn = it->kind == ItemKind::fn && it->is_extern;
        if (it->kind != ItemKind::extern_block && !c_fn) {
            error(a.span, "`@link` goes on an `extern \"C\"` block or a C function, naming the C library they're in");
            return;
        }
        auto plain = [](const Expr* e) {
            return e->kind == ExprKind::string_lit && e->parts->interpolations.empty() && e->literal->parts.size() == 1;
        };
        static const char* kShape = "`@link` takes the C library's name, as in `@link(\"mpv\")` for libmpv, or a macOS "
                                    "framework's, as in `@link(framework: \"Cocoa\")`, then `os:` and the one system it's "
                                    "for, if it's for one, as in `@link(\"opengl32\", os: \"windows\")`";
        Program::Link link{it, {}, false, {}};
        bool named = false, shaped = true;
        Span name_at = a.span;
        for (std::size_t i = 0; i < a.args.size() && shaped; i++) {
            const Arg& arg = a.args[i];
            if (!plain(arg.value)) {
                shaped = false;
                break;
            }
            std::string_view v = arg.value->literal->parts[0].text;
            std::string_view key = arg.name ? text(arg.name) : std::string_view();
            if (!arg.name && i == 0) {
                link.name = v;
                named = true;
                name_at = arg.span;
            } else if (key == "framework" && !named) {
                link.name = v;
                link.framework = true;
                named = true;
                name_at = arg.span;
            } else if (key == "os" && named && link.os.empty()) {
                if (v != "windows" && v != "linux" && v != "macos" && v != "ios") {
                    error(arg.span, q(v) + " isn't a system Calx builds for: `os:` is \"windows\", \"linux\", \"macos\" or \"ios\"");
                    return;
                }
                link.os = v;
            } else {
                shaped = false;
            }
        }
        if (!shaped || !named) {
            error(a.span, kShape);
            return;
        }
        // The name goes to the linker as `-lNAME` or `-framework NAME`, so it's a name, never an option.
        std::string_view n = link.name;
        bool ok = !n.empty() && n[0] != '-' && n[0] != '.';
        for (char c : n) {
            ok = ok && (std::isalnum(static_cast<unsigned char>(c)) || c == '_' || c == '-' || c == '.' || c == '+' ||
                        (link.framework && c == ' '));
        }
        if (!ok) {
            error(name_at, q(n) + " isn't a library's name: `@link` takes the name the linker's `-l` does, such as \"mpv\" "
                                  "for libmpv.so, libmpv.dylib or mpv.lib, and `calx build -L FOLDER` says where to find it");
            return;
        }
        prog_.links.push_back(link);
    }

    // CLX-737: `@link_name("memmove")` on a C function: the C function it calls, which it declares
    // under its own name and with its own types, such as integer addresses where another module's
    // declaration has pointers.
    void check_link_name(Item* it, const Attribute& a) {
        if (it->kind != ItemKind::fn || !it->is_extern) {
            error(a.span, "`@link_name` goes on a C function, naming the C function it calls, as in "
                          "`@link_name(\"memmove\") fn move_at(to: usize, from: usize, n: usize) -> usize`");
            return;
        }
        if (!it->link_name.empty()) {
            error(a.span, "`@link_name` is already on " + q(text(it->name)));
            return;
        }
        const Expr* e = a.args.size() == 1 && !a.args[0].name ? a.args[0].value : nullptr;
        if (!e || e->kind != ExprKind::string_lit || !e->parts->interpolations.empty() || e->literal->parts.size() > 1) {
            error(a.span, "`@link_name` takes the name of the C function it calls, as a string literal, such as "
                          "`@link_name(\"memmove\")`");
            return;
        }
        std::string_view n = e->literal->parts.empty() ? std::string_view() : e->literal->parts[0].text;
        bool ident = !n.empty() && !(n[0] >= '0' && n[0] <= '9');
        for (char c : n) ident = ident && (std::isalnum(static_cast<unsigned char>(c)) || c == '_');
        if (n.empty()) {
            error(a.args[0].span, "`@link_name` needs the name of the C function it calls, which can't be empty");
        } else if (!ident) {
            error(a.args[0].span, q(n) + " isn't a C function's name: it's letters, digits and `_`, and doesn't start with a digit");
        } else if (n.substr(0, 3) == "cx_" || n.substr(0, 5) == "calx_") {
            error(a.args[0].span, "names that start with `cx_` or `calx_` are the runtime's, so `@link_name` can't call " + q(n));
        } else if (c_word_kind(n) == CWord::c) {
            error(a.args[0].span, q(n) + " is a word of C's, so no C function has that name");
        } else {
            it->link_name = n;
        }
    }

    // `@repr(c)` or `@repr(c, "replay_packet")` on a struct: C lays one out the same way, so a C
    // function or an `@export_c` one can take a pointer to it, by that name in a library's header.
    // On an enum: the header has its numbers, so C can write them by name.
    void check_repr(Item* it, const Attribute& a, const Item* owner) {
        bool is_enum = it->kind == ItemKind::enum_;
        std::string what = is_enum ? "enum" : "struct";
        if ((it->kind != ItemKind::struct_ && !is_enum) || owner) {
            error(a.span, "`@repr(c)` is for a struct, one that C is given a pointer to, or an enum, whose numbers C is given");
            return;
        }
        if (it->repr_c) {
            error(a.span, "`@repr` is already on " + q(text(it->name)));
            return;
        }
        auto named = [&](const Arg& arg, std::string_view s) {
            const Expr* e = arg.value;
            return !arg.name && e && e->kind == ExprKind::name && e->path.parts.size() == 1 && text(e->path.parts[0]) == s;
        };
        bool is_union = !a.args.empty() && named(a.args[0], "c_union");
        if (is_union && is_enum) {
            error(a.span, "`@repr(c_union)` is for a struct, whose fields then share their bytes as a C union's do");
            return;
        }
        auto word = [&](const Arg& arg) { return is_union || named(arg, "c"); };
        auto plain = [](const Arg& arg) {
            const Expr* e = arg.value;
            return !arg.name && e && e->kind == ExprKind::string_lit && e->parts->interpolations.empty() && e->literal->parts.size() == 1;
        };
        if (a.args.empty() || a.args.size() > 2 || !word(a.args[0]) || (a.args.size() == 2 && !plain(a.args[1]))) {
            error(a.span, "`@repr` takes `c`, and then the " + what + "'s name in C if it isn't its own, such as `@repr(c)` or "
                          "`@repr(c, \"app_config\")`");
            return;
        }
        if (!it->generics.empty()) {
            error(a.span, is_enum ? "an `@repr(c)` enum can't be generic, since C has one set of numbers for it"
                                  : "an `@repr(c)` struct can't be generic, since C has one layout for it");
            return;
        }
        if (is_enum && !it->repr) {
            error(a.span, "an `@repr(c)` enum needs a representation, so that C and Calx agree on its width, such as " +
                              q("enum " + std::string(text(it->name)) + ": u32"));
            return;
        }
        std::string_view n = a.args.size() == 2 ? a.args[1].value->literal->parts[0].text : text(it->name);
        Span at = a.args.size() == 2 ? a.args[1].span : it->name_span;
        bool ident = !n.empty() && !(n[0] >= '0' && n[0] <= '9');
        for (char c : n) ident = ident && (std::isalnum(static_cast<unsigned char>(c)) || c == '_');
        if (!ident) {
            error(at, q(n) + " isn't a name C can call a" + (is_enum ? "n " : " ") + what +
                          ": it's letters, digits and `_`, and doesn't start with a digit");
        } else if (n.substr(0, 3) == "cx_" || n.substr(0, 5) == "calx_" ||
                   (is_enum && (c_constant(n).substr(0, 3) == "CX_" || c_constant(n).substr(0, 5) == "CALX_"))) {
            error(at, "names that start with `cx_` or `calx_` are the runtime's, so a" + std::string(is_enum ? "n " : " ") + what +
                          " can't be " + q(n) + " in C");
        } else if (CWord w = c_word_kind(n); w != CWord::none) {
            error(at, q(n) + (w == CWord::c ? " is a word of C's, so C" : w == CWord::cpp ? " is a word of C++'s, so C++" : " is in C's own headers, so C") +
                          " can't call a" + (is_enum ? "n " : " ") + what + " by it");
        } else {
            it->repr_c = true;
            it->c_union = is_union;
            it->repr_name = n;
        }
    }

    // An `@repr(c)` struct has a field, as C's must, and C has the types of all of them.
    void check_repr_fields(Item* s) {
        if (s->fields.empty()) {
            error(s->name_span, "an `@repr(c)` struct needs a field, since C has no empty structs");
        }
        for (const FieldDecl& f : s->fields) {
            const Type* t = f.resolved;
            if (s->c_union && f.default_value) {
                error(f.default_value->span, "a union's field can't have a default, since a union holds one field at a time");
            }
            if (!t || is_bad(t) || c_field(t)) continue;
            std::string help;
            if (t->kind == TypeKind::enum_ && !t->has_data) {
                help = ". C could put a number in it that no variant has, so hold the number, and use " +
                       q(std::string(t->name) + ".try_from") + " to read it";
            } else if (t->kind == TypeKind::struct_) {
                help = "; mark " + q(t->name) + " `@repr(c)` too";
            }
            error(f.type->span, "C has no " + name_of(t) + ", so a field of an `@repr(c)` struct can't be one: it's an integer, "
                                "a float, a `bool`, a pointer, an `extern \"C\" fn`, another `@repr(c)` struct or an array of one of "
                                "those" + help);
        }
    }

    // The `@repr(c)` structs a library's `@export_c` functions name, for the header, each after those
    // it holds, though not those it only points at. Two of one name would be one struct to C.
    void collect_c_structs() {
        std::unordered_map<std::string_view, Item*> names;
        std::unordered_set<const Type*> seen;
        std::vector<Item*> found;
        auto go = [&](auto& self, const Type* t) -> void {
            if (!t || !seen.insert(t).second) return;
            for (const Type* e : t->elems) self(self, e);
            if (t->elem) self(self, t->elem);
            if (!c_struct(t)) return;
            Item* s = t->item;
            for (const FieldDecl& f : s->fields) {
                if (f.resolved) self(self, f.resolved);
            }
            if (auto [pos, fresh] = names.emplace(s->repr_name, s); !fresh) {
                error(s->name_span, "the header would have two structs named " + q(s->repr_name) + "; give one another name, as in "
                                    "`@repr(c, \"name\")`");
                note(pos->second->name_span, "the other is here");
                return;
            }
            if (auto f = export_c_names_.find(s->repr_name); f != export_c_names_.end()) {
                error(s->name_span, "the header would have a struct and a function named " + q(s->repr_name) + "; give one another name");
                note(f->second->name_span, "the function is here");
            }
            found.push_back(s);
        };
        for (const Item* f : prog_.c_exports) {
            for (const Param& p : f->params) {
                if (p.local) go(go, p.local->type);
            }
            go(go, f->result_type);
        }
        std::unordered_set<const Item*> placed;
        auto place = [&](auto& self, Item* s) -> void {
            if (!placed.insert(s).second) return;
            for (const FieldDecl& f : s->fields) {
                const Type* t = f.resolved;
                while (t && t->kind == TypeKind::array) t = t->elem;
                if (t && c_struct(t)) self(self, t->item);
            }
            prog_.c_structs.push_back(s);
        };
        for (Item* s : found) place(place, s);
        collect_c_enums(names);
    }

    // The `@repr(c)` enums of the library's modules, for the header. An `@export_c` function takes
    // and gives their numbers, not the enums, so any of them may be one C uses. Each name the header
    // defines has to be the only one: C would take a second for the first, or not compile.
    void collect_c_enums(std::unordered_map<std::string_view, Item*>& types) {
        if (prog_.c_exports.empty()) return;
        std::unordered_map<std::string, Span> constants;
        for (Module* m : prog_.modules) {
            for (Item* en : m->items) {
                if (en->kind != ItemKind::enum_ || !en->repr_c) continue;
                const Type* t = en->declared;
                if (!t || !t->repr || t->has_data) continue;
                if (auto [pos, fresh] = types.emplace(en->repr_name, en); !fresh) {
                    error(en->name_span, "the header would have two types named " + q(en->repr_name) + "; give one another name, as in "
                                         "`@repr(c, \"name\")`");
                    note(pos->second->name_span, "the other is here");
                    continue;
                }
                if (auto f = export_c_names_.find(en->repr_name); f != export_c_names_.end()) {
                    error(en->name_span, "the header would have an enum and a function named " + q(en->repr_name) +
                                             "; give one another name");
                    note(f->second->name_span, "the function is here");
                    continue;
                }
                if (auto c = constants.find(std::string(en->repr_name)); c != constants.end()) {
                    error(en->name_span, "the header would have two things named " + q(en->repr_name) + "; give one another name");
                    note(c->second, "the other is here");
                    continue;
                }
                std::string prefix = c_constant(en->repr_name) + "_";
                for (const VariantDecl& v : en->variants) {
                    std::string_view own = text(v.name);
                    bool ascii = true;
                    for (char c : own) ascii = ascii && (std::isalnum(static_cast<unsigned char>(c)) || c == '_');
                    if (!ascii) {
                        error(v.span, "a variant of an `@repr(c)` enum is a constant in C, so its name has only `a` to `z`, digits "
                                      "and `_`");
                        continue;
                    }
                    std::string n = prefix + c_constant(own);
                    if (c_limit(n)) {
                        error(v.span, q(n) + " is a constant of C's own; give the enum another name in C, as in `@repr(c, \"name\")`");
                        continue;
                    }
                    auto [pos, fresh] = constants.emplace(n, v.span);
                    const Span* other = fresh ? nullptr : &pos->second;
                    if (auto f = export_c_names_.find(n); !other && f != export_c_names_.end()) other = &f->second->name_span;
                    if (auto s = types.find(n); !other && s != types.end()) other = &s->second->name_span;
                    if (other) {
                        error(v.span, "the header would have two things named " + q(n) + "; give one another name");
                        note(*other, "the other is here");
                    }
                }
                prog_.c_enums.push_back(en);
            }
        }
    }

    // CLX-7: `@import_module("calcite_v1")` or `@import_module("calcite_v1", "host_log")` on an
    // `extern "C"` block or C function: the WebAssembly module (and optional import name) to
    // import from when targeting `wasm32`. Ignored on native targets so the same plugin source
    // compiles both ways.
    void check_import_module(Item* it, const Attribute& a) {
        bool c_fn = it->kind == ItemKind::fn && it->is_extern;
        if (it->kind != ItemKind::extern_block && !c_fn) {
            error(a.span, "`@import_module` goes on an `extern \"C\"` block or a C function, naming its WebAssembly import module");
            return;
        }
        if (!it->import_module.empty()) {
            error(a.span, "`@import_module` is already set here");
            return;
        }
        auto plain = [](const Expr* e) {
            return e->kind == ExprKind::string_lit && e->parts->interpolations.empty() && e->literal->parts.size() <= 1;
        };
        if (a.args.empty() || a.args.size() > 2 || a.args[0].name || !plain(a.args[0].value)) {
            error(a.span, "`@import_module` takes the WebAssembly module name as a string literal, such as "
                          "`@import_module(\"calcite_v1\")`, and on a function an optional import name as a second string");
            return;
        }
        std::string_view mod = a.args[0].value->literal->parts.empty() ? std::string_view() : a.args[0].value->literal->parts[0].text;
        if (mod.empty()) {
            error(a.args[0].span, "a WebAssembly import module name can't be empty");
            return;
        }
        if (a.args.size() == 2) {
            if (!c_fn) {
                error(a.args[1].span, "an import symbol name goes on an individual `extern \"C\" fn`, not an `extern` block");
                return;
            }
            if (a.args[1].name || !plain(a.args[1].value)) {
                error(a.args[1].span, "the second argument to `@import_module` must be a plain string literal naming the imported function");
                return;
            }
            std::string_view sym = a.args[1].value->literal->parts.empty() ? std::string_view() : a.args[1].value->literal->parts[0].text;
            if (sym.empty()) {
                error(a.args[1].span, "a WebAssembly import function name can't be empty");
                return;
            }
            it->import_name = sym;
        }
        it->import_module = mod;
    }

    // `@export_c`'s arguments: the name C calls it by, as a plain string literal, then `on_panic:`
    // and what it gives back when the static library panics inside it, each one optional.
    bool export_c_args(const Attribute& a) const {
        std::size_t i = 0;
        if (i < a.args.size() && !a.args[i].name) {
            const Expr* e = a.args[i].value;
            if (e->kind != ExprKind::string_lit || !e->parts->interpolations.empty() || e->literal->parts.size() != 1) return false;
            i++;
        }
        if (i < a.args.size() && a.args[i].name) {
            const Arg& arg = a.args[i];
            if (text(arg.name) == "on_panic" ||
                (text(arg.name) == "host" && arg.value->kind == ExprKind::bool_lit && arg.value->bool_value)) i++;
        }
        return i == a.args.size();
    }

    // CLX-407: `on_panic:`, what an `@export_c` function gives C back when the static library
    // panics inside it: a constant of its result type, an integer or a `bool`, seen from the
    // module's level, as a constant's value is.
    void check_on_panic(Item* f) {
        Expr* e = f->export_on_panic;
        Type* t = f->result_type;
        if (!e || !t || is_bad(t)) return;
        if (t->kind == TypeKind::unit) {
            error(e->span, "`on_panic` is what the function gives back when it panics, and this one gives back nothing");
            return;
        }
        if (!is_int(t) && t != T.bool_) {
            error(e->span, "`on_panic` is for a function that gives back an integer or a `bool`; one that gives back " +
                               a_type(t) + " gives its zero when it panics");
            return;
        }
        InModule in(*this, f);
        std::vector<Local*> saved_visible;
        std::vector<std::size_t> saved_marks;
        saved_visible.swap(visible_);
        saved_marks.swap(scope_marks_);
        Item* saved_fn = fn_;
        Item* saved_item = current_item_;
        fn_ = nullptr;
        current_item_ = f;
        Type* vt = check(e, t);
        if (!is_bad(vt) && !(e->is_const && e->has_bits)) {
            error(e->span, "`on_panic` must be known at compile time, such as `-1` or a constant");
        }
        fn_ = saved_fn;
        current_item_ = saved_item;
        visible_.swap(saved_visible);
        scope_marks_.swap(saved_marks);
    }

    // A function C calls or is called by takes and gives C types, as plain values. `what` is "a C
    // function" or "an `@export_c` function".
    void check_c_signature(Item* f, const std::string& what) {
        for (const Param& p : f->params) {
            if (p.is_self) {
                error(p.span, what + " has no `self`");
                continue;
            }
            if (p.mode != ParamMode::read) {
                error(p.span, what + " takes plain values, so its parameters can't be `mut` or `own`; pass a pointer");
            }
            if (p.local && !is_bad(p.local->type) && !c_type(p.local->type)) {
                error(p.type->span, name_of(p.local->type) + " isn't a C type; " + what + " takes " + kCTypes +
                                        c_type_help(p.local->type));
            }
        }
        Type* r = f->result_type;
        // `-> never` is C's `noreturn`, as `exit` is.
        bool never_ok = f->is_extern;
        if (f->result && !is_bad(r) && r->kind != TypeKind::unit && !(never_ok && r->kind == TypeKind::never) && !c_type(r)) {
            error(f->result->span, name_of(r) + " isn't a C type; " + what + " returns one of " + kCTypes + ", or nothing" +
                                       c_type_help(r));
        }
    }

    void check_extern(Item* f) {
        check_signature(f);
        check_c_signature(f, "a C function");
        // One C function has one signature, wherever it's declared, but for one declared with
        // `@link_name`, whose types are its own (CLX-737).
        if (f->link_name.empty()) {
            auto [pos, fresh] = c_functions_.emplace(text(f->name), f);
            if (!fresh && !same_signature(pos->second, f)) {
                // The error goes on the program's own declaration, not the standard library's.
                const Item* here = f;
                const Item* there = pos->second;
                if (is_std_module(here->module) && !is_std_module(there->module)) std::swap(here, there);
                std::string n(text(f->name));
                error(here->name_span, "C function " + q(n) + " is declared differently in " +
                                           q(module_name(there->module)) + "; to call it with these types as well, "
                                           "mark this declaration `@link_name(\"" + n + "\")`");
                note(there->name_span, "that declaration is here");
            }
        }
        // CLX-7: optional wasm32 host hooks (`calx_panic`, `calx_write`, `calx_random`).
        // Marked used on every target so the same plugin source compiles for both native and wasm32.
        bool is_std = f->module && !f->module->name.parts.empty() && text(f->module->name.parts[0]) == "std";
        if (!is_std) {
            std::string_view fn_name = text(f->name);
            auto is_const_u8_ptr = [](const Type* t) { return t && t->kind == TypeKind::pointer && t->is_const && t->elem && t->elem->kind == TypeKind::int_ && !t->elem->is_signed && t->elem->bits == 8; };
            auto is_mut_u8_ptr = [](const Type* t) { return t && t->kind == TypeKind::pointer && !t->is_const && t->elem && t->elem->kind == TypeKind::int_ && !t->elem->is_signed && t->elem->bits == 8; };
            if (fn_name == "calx_panic") {
                bool ok = f->result_type && f->result_type->kind == TypeKind::unit && f->params.size() == 4 &&
                          f->params[0].local && is_const_u8_ptr(f->params[0].local->type) &&
                          f->params[1].local && f->params[1].local->type == T.usize &&
                          f->params[2].local && is_const_u8_ptr(f->params[2].local->type) &&
                          f->params[3].local && f->params[3].local->type == T.usize;
                if (ok) {
                    f->used = true;
                    prog_.wasm_panic_import = f;
                } else if (is_wasm(S_.target)) {
                    f->used = true;
                    error(f->name_span, "`calx_panic` must have signature `fn calx_panic(msg: *const u8, msg_len: usize, loc: *const u8, loc_len: usize)`");
                }
            } else if (fn_name == "calx_write") {
                bool ok = f->result_type && f->result_type->kind == TypeKind::unit && f->params.size() == 3 &&
                          f->params[0].local && f->params[0].local->type == T.u32 &&
                          f->params[1].local && is_const_u8_ptr(f->params[1].local->type) &&
                          f->params[2].local && f->params[2].local->type == T.usize;
                if (ok) {
                    f->used = true;
                    prog_.wasm_write_import = f;
                } else if (is_wasm(S_.target)) {
                    f->used = true;
                    error(f->name_span, "`calx_write` must have signature `fn calx_write(stream: u32, ptr: *const u8, len: usize)`");
                }
            } else if (fn_name == "calx_random") {
                bool ok = f->result_type && f->result_type->kind == TypeKind::unit && f->params.size() == 2 &&
                          f->params[0].local && is_mut_u8_ptr(f->params[0].local->type) &&
                          f->params[1].local && f->params[1].local->type == T.usize;
                if (ok) {
                    f->used = true;
                    prog_.wasm_random_import = f;
                } else if (is_wasm(S_.target)) {
                    f->used = true;
                    error(f->name_span, "`calx_random` must have signature `fn calx_random(ptr: *u8, len: usize)`");
                }
            }
        }
    }

    static bool same_signature(const Item* a, const Item* b) {
        if (a->params.size() != b->params.size() || a->result_type != b->result_type) return false;
        for (std::size_t i = 0; i < a->params.size(); i++) {
            if (!a->params[i].local || !b->params[i].local || a->params[i].local->type != b->params[i].local->type) {
                return false;
            }
        }
        return true;
    }

    // `pointer_ok` is for the places a pointer type can be written: a variable in `unsafe` code,
    // and a C function's parameters and result. Anything that holds one can't be written yet.
    // `scoped_ok` is for the places an `ArenaList` can be written: a variable, and a parameter
    // that's a view (D114).
    // The type `t` writes. It notes on `t` whether an alias is in it, and what it came to, so an
    // error can say a type the way it was written (CLX-436).
    Type* resolve_type(TypeExpr* t, bool pointer_ok = false, bool scoped_ok = false) {
        Type* r = resolve_written(t, pointer_ok, scoped_ok);
        bool via = t->via_alias;
        for (const TypeExpr* a : t->args) via = via || a->via_alias;
        if (t->inner) via = via || t->inner->via_alias;
        if (t->error) via = via || t->error->via_alias;
        t->via_alias = via;
        t->written = r;
        return r;
    }

    // `Pt` as written, where `Pt` is a type alias: the type it names, with what's written for its
    // parameters in place of them, `Pair<i32>` for `type Pair<T> = (T, T)`. It's that type, not
    // a new one, so values go between them freely (CLX-436).
    Type* alias_type(Item* a, TypeExpr* t, bool pointer_ok) {
        if (a != current_item_) mark_used(a->used);
        named_in(a, t->span.file);
        t->via_alias = true;
        Type* body = resolve_alias(a);
        if (a->type_params.empty()) {
            if (!t->args.empty()) {
                error(t->args[0]->span, q(text(a->name)) + " doesn't take generic arguments");
                return T.error;
            }
        }
        std::vector<Type*> args;
        if (!a->type_params.empty() && !generic_args(a, t->args, t->span, args)) return T.error;
        if (is_bad(body)) return T.error;
        Type* r = args.empty() ? body : subst(body, binding(a->type_params, args));
        if (r->has_pointer && !pointer_ok) {
            error(t->span, q(text(a->name)) + " is " + name_of(r) + ", which holds a pointer, and a pointer can only be the "
                           "type of a variable in `unsafe` code, a struct's field, or a parameter or result of a C function, "
                           "an `unsafe fn` or an `@export_c` function");
            return T.error;
        }
        return r;
    }

    // The type the alias `a` names, worked out once, among its own module's names and with its
    // own parameters, as a generic type's fields are.
    Type* resolve_alias(Item* a) {
        if (a->declared) return a->declared;
        if (a->resolving) {
            error(a->self_type->span, "the type alias " + q(text(a->name)) + " names itself, so it never comes to a type; "
                                      "a struct or an enum can hold itself through a `Box` or a `List`");
            a->declared = T.error;
            return T.error;
        }
        InModule in(*this, a);
        a->resolving = true;
        // Nothing of the code that asked for it means anything in it: not a function's generic
        // parameters, nor an impl's `Self`.
        std::vector<Given> outer;
        outer.swap(env_);
        Item* saved_item = current_item_;
        Type* saved_impl = current_impl_type_;
        current_item_ = a;
        current_impl_type_ = nullptr;
        push_env(a);
        Type* t = resolve_type(a->self_type, true);
        env_.swap(outer);
        current_item_ = saved_item;
        current_impl_type_ = saved_impl;
        a->resolving = false;
        if (a->declared) return a->declared;  // it named itself, which is said once
        if (a->is_pub && !is_bad(t)) public_type(t, a->self_type->span, "a `pub` type alias can't name it");
        report_unused_params(a, "isn't used by the type it names");
        a->declared = t;
        return t;
    }

    Type* resolve_written(TypeExpr* t, bool pointer_ok, bool scoped_ok) {
        switch (t->kind) {
            case TypeExprKind::named: {
                if (t->path.parts.size() == 2 && t->args.empty()) {
                    if (Type* a = assoc_path(t)) return a;
                }
                if (t->path.parts.size() != 1) {
                    error(t->span, "unknown type " + q(path_text(t->path)));
                    return T.error;
                }
                Name n = t->path.parts[0];
                if (at_cursor(n)) {
                    complete_name(true);
                    return T.error;
                }
                if (complete_module_item(n)) return T.error;
                if (n == n_Arena_ && !env_type(n)) {
                    if (!t->args.empty()) {
                        error(t->span, "`Arena` doesn't take generic arguments; the lists made from it do: `ArenaList<i32>`");
                        return T.error;
                    }
                    return T.arena;
                }
                if ((n == n_Sender_ || n == n_Receiver_) && !env_type(n)) {
                    std::string w = n == n_Sender_ ? "Sender" : "Receiver";
                    if (t->args.size() != 1) {
                        error(t->span, q(w) + " takes one generic argument, the type of its messages: " + q(w + "<i32>"));
                        return T.error;
                    }
                    Type* elem = resolve_type(t->args[0]);
                    if (is_bad(elem) || !queue_elem(elem, t->args[0]->span)) return T.error;
                    return n == n_Sender_ ? T.sender_of(elem) : T.receiver_of(elem);
                }
                if (n == n_Thread_ && !env_type(n)) {
                    if (!t->args.empty()) {
                        error(t->span, "`Thread` doesn't take generic arguments");
                        return T.error;
                    }
                    return T.thread;
                }
                if (n == n_Library_ && !env_type(n)) {
                    if (!t->args.empty()) {
                        error(t->span, "`Library` doesn't take generic arguments");
                        return T.error;
                    }
                    return T.library;
                }
                if (n == n_ArenaList_ && !env_type(n)) {
                    if (t->args.size() != 1) {
                        error(t->span, "`ArenaList` takes one generic argument, the type of its elements: `ArenaList<i32>`");
                        return T.error;
                    }
                    if (!scoped_ok) {
                        error(t->span, "an `ArenaList` can only be the type of a variable or of a parameter that isn't `own`, "
                                       "since its memory is the arena's and goes when the arena is reset");
                        return T.error;
                    }
                    Type* elem = resolve_type(t->args[0]);
                    if (is_bad(elem) || !arena_elem(elem, t->args[0]->span)) return T.error;
                    return T.arena_list_of(elem);
                }
                if (n == n_List_ && !env_type(n)) {
                    if (t->args.size() != 1) {
                        error(t->span, "`List` takes one generic argument, the type of its elements: `List<i32>`");
                        return T.error;
                    }
                    Type* elem = resolve_type(t->args[0]);
                    if (is_bad(elem)) return T.error;
                    if (elem->kind == TypeKind::unit || elem->kind == TypeKind::never) {
                        error(t->args[0]->span, "a list can't hold " + name_of(elem));
                        return T.error;
                    }
                    return T.list_of(elem);
                }
                if (n == n_Box_ && !env_type(n)) {
                    if (t->args.size() != 1) {
                        error(t->span, "`Box` takes one generic argument, the type of the value it holds: `Box<Node>`");
                        return T.error;
                    }
                    Type* elem = resolve_type(t->args[0]);
                    if (is_bad(elem) || !box_elem(elem, t->args[0]->span)) return T.error;
                    return T.box_of(elem);
                }
                if (n == n_Shared_ && !env_type(n)) {
                    if (t->args.size() != 1) {
                        error(t->span, "`Shared` takes one generic argument, the type of the value it holds: `Shared<Config>`");
                        return T.error;
                    }
                    Type* elem = resolve_type(t->args[0]);
                    if (is_bad(elem) || !shared_elem(elem, t->args[0]->span)) return T.error;
                    return T.shared_of(elem);
                }
                if (n == n_PriorityQueue_ && !env_type(n)) {
                    if (t->args.size() != 1) {
                        error(t->span, "`PriorityQueue` takes one generic argument, the type of its elements: `PriorityQueue<i32>`");
                        return T.error;
                    }
                    Type* elem = resolve_type(t->args[0]);
                    if (is_bad(elem) || !heap_elem(elem, t->args[0]->span)) return T.error;
                    return T.heap_of(elem);
                }
                if (n == n_Deque_ && !env_type(n)) {
                    if (t->args.size() != 1) {
                        error(t->span, "`Deque` takes one generic argument, the type of its elements: `Deque<i32>`");
                        return T.error;
                    }
                    Type* elem = resolve_type(t->args[0]);
                    if (is_bad(elem)) return T.error;
                    if (elem->kind == TypeKind::unit || elem->kind == TypeKind::never) {
                        error(t->args[0]->span, "a deque can't hold " + name_of(elem));
                        return T.error;
                    }
                    return T.deque_of(elem);
                }
                if ((n == n_SlotMap_ || n == n_Handle_) && !env_type(n)) {
                    bool map = n == n_SlotMap_;
                    if (t->args.size() != 1) {
                        error(t->span, map ? "`SlotMap` takes one generic argument, the type of its values: `SlotMap<Entity>`"
                                           : "`Handle` takes one generic argument, the type of the values of its slot map: `Handle<Entity>`");
                        return T.error;
                    }
                    Type* elem = resolve_type(t->args[0]);
                    if (is_bad(elem) || !slot_elem(elem, t->args[0]->span)) return T.error;
                    return map ? T.slot_map_of(elem) : T.handle_of(elem);
                }
                if (is_table_name(n) && !env_type(n)) {
                    bool map = is_map_name(n);
                    TableKind table = table_kind(n);
                    if (t->args.size() != (map ? 2u : 1u)) {
                        std::string name(text(n));
                        error(t->span, map ? q(name) + " takes two generic arguments, the types of its keys and values: " +
                                                 q(name + "<String, i32>")
                                           : q(name) + " takes one generic argument, the type of its values: " + q(name + "<i32>"));
                        return T.error;
                    }
                    std::vector<Type*> args;
                    for (TypeExpr* a : t->args) {
                        Type* x = resolve_type(a);
                        if (is_bad(x)) return T.error;
                        if (x->kind == TypeKind::unit || x->kind == TypeKind::never) {
                            error(a->span, std::string(map ? "a map" : "a set") + " can't hold " + name_of(x));
                            return T.error;
                        }
                        args.push_back(x);
                    }
                    check_key(args[0], t->args[0]->span, table);
                    return map ? T.map_of(args[0], args[1], table) : T.set_of(args[0], table);
                }
                if (Type* p = env_type(n)) {
                    if (p->length_param || p->kind == TypeKind::length) {
                        error(t->span, q(text(n)) + " is a length, a `usize`, not a type; it's an array's length, as in " +
                                           q("[T; " + std::string(text(n)) + "]"));
                        return T.error;
                    }
                    if (!t->args.empty()) {
                        error(t->args[0]->span, q(text(n)) + " doesn't take generic arguments");
                        return T.error;
                    }
                    return p;
                }
                if (n == n_Ordering_) {
                    if (!t->args.empty()) {
                        error(t->args[0]->span, "`Ordering` doesn't take generic arguments");
                        return T.error;
                    }
                    return ordering_type();
                }
                if (text(n) == "never" && !find_item(n)) {
                    error(t->span, "`never` is only what a function returns, for one that never returns, as in "
                                   "`fn die(why: String) -> never`");
                    return T.error;
                }
                Type* r = primitive_name(n);
                if (!r) {
                    Item* it = n == n_Self_ && current_impl_type_ ? nullptr : find_item(n);
                    if (n == n_Self_ && current_impl_type_) {
                        r = current_impl_type_;
                    } else if (it && is_type_item(it)) {
                        r = it->declared;
                        if (it != current_item_) mark_used(it->used);
                        named_in(it, t->span.file);
                        if (!it->type_params.empty()) return generic_type(it, t->args, t->span);
                    } else if (it && it->kind == ItemKind::type_alias) {
                        return alias_type(it, t, pointer_ok);
                    } else if (it && it->kind == ItemKind::interface) {
                        mark_used(it->used);
                        error(t->span, q(text(n)) + " is an interface, not a type; take a generic parameter with it as a "
                                                    "bound, such as " + q("<T: " + std::string(text(n)) + ">") +
                                                    ", or hold a value of any type with it as " + q("dyn " + std::string(text(n))));
                        return T.error;
                    } else if (it) {
                        error(t->span, q(text(n)) + " isn't a type");
                        return T.error;
                    } else {
                        if (!failed_import(n) && !module_item_error(t->span, n) && !module_name_error(t->span, n, "a type")) {
                            error(t->span, "unknown type " + q(text(n)));
                        }
                        return T.error;
                    }
                }
                if (!t->args.empty()) {
                    error(t->args[0]->span, name_of(r) + " doesn't take generic arguments");
                    return T.error;
                }
                return r;
            }
            case TypeExprKind::tuple: {
                if (t->args.empty()) return T.unit;
                std::vector<Type*> elems;
                bool bad = false;
                for (TypeExpr* a : t->args) {
                    Type* et = resolve_type(a);
                    if (et->kind == TypeKind::unit || et->kind == TypeKind::never) {
                        error(a->span, "a tuple can't hold " + name_of(et));
                        bad = true;
                    }
                    bad = bad || is_bad(et);
                    elems.push_back(et);
                }
                if (elems.size() < 2) {
                    error(t->span, "a tuple needs at least two elements");
                    return T.error;
                }
                return bad ? T.error : T.tuple_of(elems);
            }
            case TypeExprKind::array: {
                Type* elem = resolve_type(t->inner);
                // `[T; N]`, where `N` is a length parameter, or what an instance has for it (CLX-323).
                if (t->length->kind == ExprKind::name && t->length->path.parts.size() == 1 && t->length->parts->type_args.empty()) {
                    Type* n = env_type(t->length->path.parts[0]);
                    if (n && (n->kind == TypeKind::length || n->length_param)) {
                        if (is_bad(elem)) return T.error;
                        if (elem->kind == TypeKind::unit || elem->kind == TypeKind::never) {
                            error(t->inner->span, "an array can't hold " + name_of(elem));
                            return T.error;
                        }
                        return T.array_sized(elem, n);
                    }
                }
                Type* len_t = check(t->length, T.usize);
                if (is_bad(elem) || is_bad(len_t)) return T.error;
                if (!t->length->has_bits) {
                    error(t->length->span, "an array's length must be a constant");
                    return T.error;
                }
                if (elem->kind == TypeKind::unit || elem->kind == TypeKind::never) {
                    error(t->inner->span, "an array can't hold " + name_of(elem));
                    return T.error;
                }
                // C has no array of no elements, and an array of none holds nothing to read.
                if (t->length->const_bits == 0) {
                    error(t->length->span, "an array holds at least one element; for none, use an empty list, " +
                                               q("List<" + std::string(elem->name) + ">()"));
                    return T.error;
                }
                return T.array_of(elem, t->length->const_bits);
            }
            case TypeExprKind::length:
                // A length, `8`, written where a type goes (CLX-324).
                error(t->span, q(span_source(t->span)) + " is a length, not a type; a length goes only to a length "
                                                         "parameter, `const N: usize`");
                return T.error;
            case TypeExprKind::self:
                if (current_impl_type_) return current_impl_type_;
                error(t->span, "`Self` only means something inside an impl block");
                return T.error;
            case TypeExprKind::optional: {
                Type* inner = resolve_type(t->inner);
                if (is_bad(inner)) return T.error;
                // `T?` is fine whatever `T` stands for, even an optional: the nesting comes from the
                // generic code, not from writing `i32??`.
                if (t->inner->kind == TypeExprKind::named && t->inner->path.parts.size() == 1 &&
                    env_type(t->inner->path.parts[0])) {
                    return T.optional_of(inner);
                }
                return optional_type(inner, t->span);
            }
            case TypeExprKind::fn: {
                if (t->callable && !callable_ok_) {
                    error(t->span, "`Fn(...)` is what a closure is called as, a bound: write it as a parameter's type, "
                                   "`f: Fn(i32) -> i32`, or a generic parameter's, `<F: Fn(i32) -> i32>`; a variable or a "
                                   "field holds a plain `fn(...)`");
                    return T.error;
                }
                // D122: a plain function as a value. Its parameters are written as a function's are,
                // with their modes, and pointers go only to and from an `unsafe fn`.
                bool fn_rejected = (t->c_abi || t->is_unsafe) &&
                                   !note_unsafe_use(t->span, t->c_abi ? "an `extern \"C\" fn` type" : "an `unsafe fn` type");
                if (fn_rejected) safe_only_suppress_++;
                std::vector<Type*> params;
                std::vector<std::uint8_t> modes;
                bool bad = false;
                for (std::size_t i = 0; i < t->args.size(); i++) {
                    Type* p = resolve_type(t->args[i], t->is_unsafe, t->modes[i] != ParamMode::own);
                    if (p->kind == TypeKind::unit) {
                        error(t->args[i]->span, "a parameter can't be `()`");
                        p = T.error;
                    }
                    bad = bad || is_bad(p);
                    params.push_back(p);
                    modes.push_back(static_cast<std::uint8_t>(t->modes[i]));
                }
                Type* result = t->inner ? resolve_type(t->inner, t->is_unsafe) : T.unit;
                if (fn_rejected) safe_only_suppress_--;
                if (t->inner && result->kind == TypeKind::unit) {
                    error(t->inner->span, "leave out `-> ()`: a function without `->` returns nothing");
                }
                if (is_bad(result)) return T.error;
                if (t->error) {
                    Type* e = resolve_type(t->error);
                    if (is_bad(e)) return T.error;
                    if (e->kind == TypeKind::unit || e->kind == TypeKind::never) {
                        error(t->error->span, "a function can't fail with " + name_of(e) + "; give the error a type, such as an enum");
                        return T.error;
                    }
                    if (result->kind == TypeKind::never) {
                        error(t->inner->span, "a function that can fail can't return `never`");
                        return T.error;
                    }
                    if (holds_pointer(result, t->inner) || holds_pointer(e, t->error)) return T.error;
                    result = result_of(result, e);
                }
                if (bad) return T.error;
                // CLX-333: a C function's address takes and gives what a C function declared with
                // `extern "C"` does.
                if (t->c_abi) {
                    for (std::size_t i = 0; i < t->args.size(); i++) {
                        if (t->modes[i] != ParamMode::read) {
                            error(t->args[i]->span, "a C function takes plain values, so its parameters can't be `mut` or `own`; "
                                                    "pass a pointer");
                            bad = true;
                        } else if (!c_type(params[i])) {
                            error(t->args[i]->span, name_of(params[i]) + " isn't a C type; a C function takes " + kCTypes);
                            bad = true;
                        }
                    }
                    if (t->error) {
                        error(t->error->span, "a C function can't fail; give it a result, and check it in Calx");
                        bad = true;
                    } else if (result->kind != TypeKind::unit && !c_type(result)) {
                        error(t->inner->span, name_of(result) + " isn't a C type; a C function returns one of " + kCTypes +
                                                  ", or nothing");
                        bad = true;
                    }
                    if (bad) return T.error;
                }
                return T.fn_of(params, modes, result, t->is_unsafe, t->c_abi);
            }
            case TypeExprKind::pointer: {
                bool ptr_rejected = !note_unsafe_use(t->span, "a raw pointer type");
                if (!pointer_ok && !ptr_rejected) {
                    error(t->span, "a pointer can only be the type of a variable in `unsafe` code, a struct's field, or a "
                                   "parameter or result of a C function, an `unsafe fn` or an `@export_c` function");
                    return T.error;
                }
                if (ptr_rejected) safe_only_suppress_++;
                Type* inner = resolve_type(t->inner, true);
                if (ptr_rejected) safe_only_suppress_--;
                if (is_bad(inner)) return T.error;
                if (inner->kind == TypeKind::unit || inner->kind == TypeKind::never) {
                    error(t->inner->span, "a pointer can't point to " + name_of(inner) + "; point to a `u8`");
                    return T.error;
                }
                return T.pointer_of(inner, t->is_const);
            }
            case TypeExprKind::dyn: {
                // `dyn Shape`: a value of any type with `Shape` (CLX-72).
                if (t->inner->kind != TypeExprKind::named || t->inner->path.parts.size() != 1) {
                    error(t->span, "`dyn` takes an interface, as in `dyn Shape`");
                    return T.error;
                }
                Item* iface = resolve_interface(t->inner);
                return iface ? dyn_type(iface) : T.error;
            }
        }
        return T.error;
    }

    // `dyn I`, for an interface or an instance of a generic one.
    Type* dyn_type(Item* iface) {
        bool open = false;
        for (Type* a : iface->type_args) open = open || a->open;
        return T.dyn_of(iface, ctx_.arena.copy("dyn " + iface_text(iface)), open);
    }

    // --- `dyn` (CLX-72) ---------------------------------------------------------------------
    //
    // A `dyn I` holds a value of any type that implements `I`, and calls its methods through a
    // table of that type's functions. The table has the methods that take `self` or `mut self`
    // and mention `Self` nowhere else, in the order the interface declares them; a function
    // without `self`, a constant, and a method that takes or gives back a `Self` can't be called
    // through it, since which type it is isn't known.

    // Why the interface's function `f` can't be in a table, or empty if it can.
    std::string not_in_table(const Item* f) const {
        const Item* g = iface_root(f->interface_item);
        Type* self = g->type_params[0];
        if (f->params.empty() || text(f->params[0].name) != "self") return "it doesn't take `self`";
        if (f->params[0].mode == ParamMode::own) return "it takes `own self`, and the value stays in the `dyn`";
        for (std::size_t i = 1; i < f->params.size(); i++) {
            if (f->params[i].local && mentions_any(f->params[i].local->type, Slice<Type*>({&self, 1}))) {
                return "its parameter " + q(text(f->params[i].name)) + " mentions `Self`";
            }
        }
        if (f->result_type && mentions_any(f->result_type, Slice<Type*>({&self, 1}))) return "what it gives back mentions `Self`";
        if (!f->generics.empty()) return "it's generic";
        return "";
    }

    // The interface's functions in a `dyn`'s table, in order.
    std::vector<Item*> dyn_methods(const Item* iface) {
        std::vector<Item*> out;
        for (Item* m : iface_root(iface)->members) {
            // One written twice, which is an error already, isn't set up as the interface's.
            if (m->kind != ItemKind::fn || !m->interface_item) continue;
            check_signature(m);
            if (not_in_table(m).empty()) out.push_back(m);
        }
        return out;
    }

    // The functions `t` has for the methods in a `dyn I`'s table, its own or the interface's
    // defaults, made for `t`.
    std::vector<Item*> dyn_table(Type* t, Item* iface, Span site) {
        std::vector<Item*> out;
        std::vector<Type*> args{t};
        args.insert(args.end(), iface->type_args.begin(), iface->type_args.end());
        for (Item* f : dyn_methods(iface)) {
            Item* x = impl_fn(f, args, site);
            if (!x) return {};
            out.push_back(x);
        }
        return out;
    }

    // `e`, of type `t`, where a `dyn I` is wanted: it becomes one when `t` implements `I`.
    bool to_dyn(Expr* e, Type* t, Type* want) {
        if (t->kind == TypeKind::dyn || t->kind == TypeKind::never) return false;
        if (t->scoped || t->kind == TypeKind::closure || handle_inside(t)) return false;
        if (!satisfies(t, want->item)) return false;
        ExprParts& parts = e->add(ctx_.arena);
        parts.to_dyn = want;
        parts.dyn_fns = {};
        if (!t->open && !want->open) {
            std::vector<Item*> fns = dyn_table(t, want->item, e->span);
            parts.dyn_fns = ctx_.arena.copy(fns);
        }
        return true;
    }

    // A `mut dyn I` parameter can be given a new value, so its argument must be a `dyn I` already.
    void mut_dyn(Expr* v) {
        error(v->span, "a `mut` parameter of type " + name_of(v->parts->to_dyn) + " takes a variable of that type, since it can be given "
                       "a value of another; this is " + a_type(v->type));
        if (Local* root = place_root(v)) root->used = root->mutated = true;
    }

    // `d.m(...)` on a `dyn I`: the interface's function, called through the table. Its arguments
    // are checked as for any call of it, with the interface's arguments in place of its
    // parameters and `Self` left as it is, since which type it is isn't known.
    Type* dyn_call(Expr* e, Type* recv, Type* expected) {
        Expr* callee = e->callee;
        Item* iface = recv->item;
        Item* g = iface_root(iface);
        Item* f = interface_member(g, callee->member);
        if (!f || f->kind != ItemKind::fn) {
            error(callee->span, name_of(recv) + " has no method " + q(text(callee->member)) +
                                    (f ? "; " + q(text(f->name)) + " is a constant of the interface, which a `dyn` doesn't have"
                                       : std::string()));
            check_args(e);
            return T.error;
        }
        std::vector<Item*> table = dyn_methods(iface);
        auto at = std::find(table.begin(), table.end(), f);
        if (at == table.end()) {
            error(callee->span, q(text(f->name)) + " can't be called through a `dyn`, since " + not_in_table(f));
            check_args(e);
            return T.error;
        }
        Subst s{{g->type_params[0], g->type_params[0]}};
        for (std::size_t k = 1; k < g->type_params.size() && k - 1 < iface->type_args.size(); k++) {
            s[g->type_params[k]] = iface->type_args[k - 1];
        }
        dyn_self_ = true;
        Type* result = fn_call(e, f, callee->lhs, expected, std::move(s), callee->parts->type_args);
        e->call = CallKind::dyn;
        e->item = f;
        e->field_index = static_cast<std::uint32_t>(at - table.begin());
        return result;
    }

    // The functions in a `dyn I`'s table, for C: each as a `fn` type without its receiver, and
    // in `modes` whether it takes `mut self`.
    void dyn_signatures(Type* t) {
        Item* g = iface_root(t->item);
        Subst s;
        for (std::size_t k = 1; k < g->type_params.size() && k - 1 < t->item->type_args.size(); k++) {
            s[g->type_params[k]] = t->item->type_args[k - 1];
        }
        std::vector<Type*> fns;
        std::vector<std::uint8_t> recv;
        for (Item* f : dyn_methods(t->item)) {
            std::vector<Type*> params;
            std::vector<std::uint8_t> modes;
            for (std::size_t i = 1; i < f->params.size(); i++) {
                params.push_back(f->params[i].local ? subst(f->params[i].local->type, s) : T.error);
                modes.push_back(static_cast<std::uint8_t>(f->params[i].mode));
            }
            Type* result = f->result_type ? subst(f->result_type, s) : T.unit;
            fns.push_back(T.fn_of(params, modes, result, false));
            recv.push_back(static_cast<std::uint8_t>(f->params[0].mode));
        }
        t->elems = ctx_.arena.copy(fns);
        t->modes = ctx_.arena.copy(recv);
    }

    // `T?`, or an error for the types an optional can't hold.
    Type* optional_type(Type* inner, Span span) {
        if (inner->kind == TypeKind::optional && !instance_mode_) {
            error(span, "an optional can't hold another optional; use an enum to tell the cases apart");
            return T.error;
        }
        if (inner->kind == TypeKind::unit || inner->kind == TypeKind::never) {
            error(span, "an optional can't hold " + name_of(inner) + "; use a `bool`");
            return T.error;
        }
        return T.optional_of(inner);
    }

    std::string path_text(const Path& p) const {
        std::string s;
        for (std::size_t i = 0; i < p.parts.size(); i++) {
            if (i) s += '.';
            s += text(p.parts[i]);
        }
        return s;
    }


    // Whether `f`'s parameters and result can be pointers (CLX-332): a C function's, an `unsafe
    // fn`'s, whose callers are `unsafe` code, and an `@export_c` function's, which C calls. Using
    // the pointer, in the body or at the call, is `unsafe` all the same.
    static bool pointers_ok(const Item* f) { return f->is_extern || f->is_unsafe || f->export_c; }

    void check_signature(Item* f) {
        if (f->checked_signature) return;
        f->checked_signature = true;
        InModule in(*this, f);
        bool sig_suppress = false;
        if (!f->origin) {
            if (f->is_extern) {
                sig_suppress = S_.check_opt.safe_only && !module_allows_unsafe(scope_->module);
            } else if (f->is_unsafe) {
                sig_suppress = !note_unsafe_use(f->name_span, "`unsafe fn`");
                if (sig_suppress) f->used = true;
            }
        }
        if (sig_suppress) safe_only_suppress_++;
        Type* saved_impl = current_impl_type_;
        std::size_t mark = push_env(f);
        current_impl_type_ = f->impl_type;
        const Param* defaulted = nullptr;  // the first parameter with a default
        for (std::size_t i = 0; i < f->params.size(); i++) {
            Param& p = f->params[i];
            if (p.default_value && !defaulted) defaulted = &p;
            if (!p.default_value && defaulted) {
                error(p.span, "a parameter without a default can't follow one with a default; move " + q(text(p.name)) +
                                  " before " + q(text(defaulted->name)));
            }
            Type* t;
            if (p.is_self) {
                if (!f->impl_type) {
                    error(p.span, "`self` is only allowed in a function in an impl block");
                    t = T.error;
                } else if (i != 0) {
                    error(p.span, "`self` must be the first parameter");
                    t = T.error;
                } else {
                    t = p.type ? resolve_type(p.type) : f->impl_type;
                    if (p.type && !is_bad(t) && t != f->impl_type) {
                        error(p.type->span, "`self` must be " + a_type(f->impl_type));
                    }
                }
            } else {
                t = resolve_type(p.type, pointers_ok(f), !f->is_extern && p.mode != ParamMode::own);
            }
            if (t->kind == TypeKind::unit) error(p.type->span, "a parameter can't be `()`");
            if (i == 0 && f->impl_type && t == f->impl_type) f->is_method = true;
            auto* l = ctx_.arena.make<Local>();
            l->name = p.name;
            l->type = t;
            l->span = p.span;
            l->is_param = true;
            l->mode = p.mode;
            l->is_view = p.mode == ParamMode::mut || (p.mode == ParamMode::read && is_view_type(t));
            p.local = l;
            if (p.default_value) check_default(f, p, t);
        }
        f->result_type = !f->result ? T.unit : names_never(f->result) ? T.never : resolve_type(f->result, pointers_ok(f));
        if (exported(f)) {
            for (const Param& p : f->params) {
                if (p.local && p.type) public_type(p.local->type, p.type->span, "a `pub` function can't take it");
            }
            if (f->result) public_type(f->result_type, f->result->span, "a `pub` function can't return it");
        }
        // An instance's generic result can be `()`, as `isolate`'s is for a closure that gives nothing.
        if (f->result && f->result_type->kind == TypeKind::unit && !f->origin) {
            error(f->result->span, "leave out `-> ()`: a function without `->` returns nothing");
        }
        if (f->error) f->result_type = fails_with(f, f->result_type);
        pop_env(mark);
        current_impl_type_ = saved_impl;
        if (sig_suppress) safe_only_suppress_--;
    }

    // `-> never`: a function that never returns, as `panic` doesn't (CLX-153). Calls to it have
    // the type `never`, which fits any type, so `x ?? die("...")` works, and code after one is
    // never reached.
    bool names_never(TypeExpr* t) {
        return t->kind == TypeExprKind::named && t->path.parts.size() == 1 && t->args.empty() &&
               text(t->path.parts[0]) == "never" && !find_item(t->path.parts[0]);
    }

    // `n: i32 = 3`, a parameter's default: a constant that a call leaving the parameter out
    // passes. It's checked once, here, seeing only module-level names, as a constant's value is.
    void check_default(Item* f, Param& p, Type* t) {
        Expr* v = p.default_value;
        if (is_bad(t)) return;
        if (p.is_self) {
            error(v->span, "`self` can't have a default");
            return;
        }
        if (p.mode == ParamMode::mut) {
            error(v->span, "a `mut` parameter can't have a default, since the function changes the variable it's given");
            return;
        }
        if (mentions_any(t, f->type_params)) {
            error(v->span, "a parameter whose type is generic can't have a default yet");
            return;
        }
        // Nothing a call passes for it owns memory: a literal's `String` points at the program's
        // text, an empty list points at nothing, and `none` has no payload (CLX-108).
        const Type* inner = t->kind == TypeKind::optional ? t->elem : t;
        bool empty_list = t->kind == TypeKind::list && v->kind == ExprKind::array_lit && v->parts->elems.size() == 0 && !v->parts->repeat;
        bool absent = t->kind == TypeKind::optional && v->kind == ExprKind::none_lit;
        if (!absent && !empty_list && !is_copy(inner) && inner != T.string) {
            if (t->kind == TypeKind::optional) {
                error(v->span, a_type(t) + " parameter can only have `none` as its default");
            } else {
                error(v->span, a_type(t) + " parameter can't have this default; use a `Copy` type, a `String`, an optional of either, "
                                           "a list with `[]`, or an optional with `none`");
            }
            return;
        }
        std::vector<Local*> saved_visible;
        std::vector<std::size_t> saved_marks;
        saved_visible.swap(visible_);
        saved_marks.swap(scope_marks_);
        Item* saved_fn = fn_;
        Item* saved_item = current_item_;
        fn_ = nullptr;
        current_item_ = f;
        Type* vt = check(v, t);
        if (!is_bad(vt) && !known(v)) error(v->span, "a parameter's default must be a constant, such as a literal or a `const`");
        visible_.swap(saved_visible);
        scope_marks_.swap(saved_marks);
        fn_ = saved_fn;
        current_item_ = saved_item;
    }

    // Whether `t`, which `T ! E` would hold, is or holds a pointer: a pointer is only ever a value of
    // its own (D23), so no call of such a function could be used.
    bool holds_pointer(const Type* t, const TypeExpr* at) {
        if (!t->has_pointer) return false;
        error(at->span, "a function that can fail can't give a pointer, since a pointer can't be inside another type yet; "
                        "return a null pointer when it fails, or a struct with the pointer in a field");
        return true;
    }

    // `-> T ! E`: the function returns a `T` or fails with an `E`.
    Type* fails_with(Item* f, Type* ok) {
        Type* e = resolve_type(f->error);
        if (is_bad(e) || is_bad(ok)) return T.error;
        if (f->is_extern) {
            error(f->error->span, "a C function can't fail; declare what it returns, and check it in Calx");
            return T.error;
        }
        if (e->kind == TypeKind::unit || e->kind == TypeKind::never) {
            error(f->error->span, "a function can't fail with " + name_of(e) + "; give the error a type, such as an enum");
            return T.error;
        }
        if (ok->kind == TypeKind::never) {
            error(f->result->span, "a function that can fail can't return `never`");
            return T.error;
        }
        if (holds_pointer(ok, f->result) || holds_pointer(e, f->error)) return T.error;
        if (exported(f)) public_type(e, f->error->span, "a `pub` function can't fail with it");
        return result_of(ok, e);
    }

    // What a constant can be: a number, `bool`, `char`, `rune` or `str`, or an array or tuple of
    // them, such as a table of coefficients or of names.
    bool const_type(Type* t) {
        if (t == T.str) return true;
        if (t->kind == TypeKind::array) return const_type(t->elem);
        if (t->kind == TypeKind::tuple) {
            for (Type* x : t->elems) {
                if (!const_type(x)) return false;
            }
            return true;
        }
        // A struct whose fields all are, made by a literal of constants or by `Name()` (CLX-247).
        if (t->kind == TypeKind::struct_) {
            Item* s = struct_fields(t);
            if (!s) return false;
            for (FieldDecl& f : s->fields) {
                if (!f.resolved || !const_type(f.resolved)) return false;
            }
            return true;
        }
        return is_numeric(t) || t->kind == TypeKind::bool_ || t->kind == TypeKind::char_ || t->kind == TypeKind::rune;
    }

    // A struct type's item with its fields' types worked out, or null if they're still being
    // worked out, as when a field's type names the constant asking.
    Item* struct_fields(Type* t) {
        Item* s = t->item;
        if (!s || t->open) return nullptr;
        if (!s->resolved) {
            if (s->resolving) return nullptr;
            resolve_fields(s);
        }
        return s->resolved ? s : nullptr;
    }

    // A `String`, or an array, tuple or struct with one in it, which a constant can't be.
    bool holds_string(Type* t) {
        if (t == T.string) return true;
        if (t->kind == TypeKind::array) return holds_string(t->elem);
        if (t->kind == TypeKind::tuple) {
            for (Type* x : t->elems) {
                if (holds_string(x)) return true;
            }
        }
        if (t->kind == TypeKind::struct_) {
            if (Item* s = struct_fields(t)) {
                for (FieldDecl& f : s->fields) {
                    if (f.resolved && holds_string(f.resolved)) return true;
                }
            }
        }
        return false;
    }

    // Whether an expression's value is known at compile time: a constant, or an array, tuple or
    // struct literal of them. A struct literal's fields left out have their defaults, which are
    // constants.
    static bool known(const Expr* e) {
        if (e->is_const) return true;
        if (e->kind == ExprKind::struct_lit) {
            for (const Expr* x : e->parts->elems) {
                if (x && !known(x)) return false;
            }
            return true;
        }
        if (e->kind != ExprKind::array_lit && e->kind != ExprKind::tuple) return false;
        if (e->parts->repeat) return !e->parts->elems.empty() && known(e->parts->elems[0]);
        for (const Expr* x : e->parts->elems) {
            if (!known(x)) return false;
        }
        return true;
    }

    // The type to suggest for a constant written without one, from how its value is written: a
    // string's `str`, a number's suffix or its default, an array's length and its first
    // element's type. Empty where the value doesn't say (CLX-306).
    static std::string const_type_hint(const Expr* v) {
        if (!v) return "";
        switch (v->kind) {
            case ExprKind::string_lit: return v->literal->name ? "" : "str";
            case ExprKind::int_lit: return v->literal->suffix.empty() ? "i32" : std::string(v->literal->suffix);
            case ExprKind::float_lit: return v->literal->suffix.empty() ? "f64" : std::string(v->literal->suffix);
            case ExprKind::bool_lit: return "bool";
            case ExprKind::char_lit: return "rune";
            case ExprKind::unary: return v->op == Op::log_not ? "bool" : const_type_hint(v->lhs);
            case ExprKind::binary: {
                if (v->op >= Op::eq) return "bool";
                std::string l = const_type_hint(v->lhs);
                if (v->op == Op::shl || v->op == Op::shr || v->op == Op::ushr || v->op == Op::coalesce) return l;
                // A suffix on either side says the type; failing that, a float on either side.
                std::string r = const_type_hint(v->rhs);
                if (l.empty() || l == "i32" || (l == "f64" && r != "i32")) return r.empty() ? l : r;
                return l;
            }
            case ExprKind::array_lit: {
                if (v->parts->repeat || v->parts->elems.empty()) return "";
                std::string e = const_type_hint(v->parts->elems[0]);
                return e.empty() ? "" : "[" + e + "; " + std::to_string(v->parts->elems.size()) + "]";
            }
            default: return "";
        }
    }

    // What to say of a constant written without a type.
    std::string untyped_const(const Item* c) {
        std::string hint = const_type_hint(c->value);
        std::string with = c->value ? " = ..." : "";
        if (hint.empty()) {
            return "give the constant a type, its value's: " + q("const " + std::string(text(c->name)) + ": Type" + with);
        }
        return "give the constant a type: " + q("const " + std::string(text(c->name)) + ": " + hint + with);
    }

    void check_const(Item* c) {
        if (c->declared) return;
        InModule in(*this, c);
        if (checking_consts_.count(c)) {
            error(c->name_span, "constant " + q(text(c->name)) + " refers to itself");
            c->declared = T.error;
            return;
        }
        if (!c->type && !c->result_type) {
            error(c->name_span, untyped_const(c));
            c->declared = T.error;
            return;
        }
        checking_consts_.emplace(c, true);
        // A constant sees only module-level names, even when a function body asks for it first.
        std::vector<Local*> saved_visible;
        std::vector<std::size_t> saved_marks;
        saved_visible.swap(visible_);
        saved_marks.swap(scope_marks_);
        Item* saved_fn = fn_;
        Item* saved_item = current_item_;
        Type* saved_impl = current_impl_type_;
        fn_ = nullptr;
        current_item_ = c;
        current_impl_type_ = c->impl_type;
        Type* t = c->type ? resolve_type(c->type) : c->result_type;
        if (c->type && c->result_type && !is_bad(t) && !is_bad(c->result_type) && t != c->result_type) {
            error(c->type->span, q(text(c->name)) + " is " + a_type(c->result_type) + " in " + q(text(c->interface_item->name)));
            t = T.error;
        }
        if (!c->value) {
            error(c->name_span, "constant " + q(text(c->name)) + " needs a value");
        } else if (!is_bad(t)) {
            if (holds_string(t)) {
                error(c->type->span, std::string(t == T.string ? "a constant can't be" : "a constant can't hold") +
                                         " a `String`, which owns its memory; write `str`, which is a `String` where one is wanted");
            } else if (!const_type(t)) {
                not_yet(c->type->span, "constants of this type");
            } else if (c->value->kind == ExprKind::string_lit && !c->value->parts->interpolations.empty()) {
                error(c->value->span, "a constant's text must be known at compile time, so it can't interpolate `{...}`; "
                                      "write `\\{` for a brace");
            } else {
                if (c->type) expect_written(c->value, c->type);
                Type* vt = check(c->value, t);
                if (!is_bad(vt) && !known(c->value)) {
                    error(c->value->span, "a constant's value must be known at compile time");
                }
                // Integers are written where they're used; floats, `str`s, arrays, tuples and
                // structs are C constants.
                if (is_float(t) || t == T.str || t->kind == TypeKind::array || t->kind == TypeKind::tuple ||
                    t->kind == TypeKind::struct_) {
                    prog_.consts.push_back(c);
                }
            }
        }
        checking_consts_.erase(c);
        visible_.swap(saved_visible);
        scope_marks_.swap(saved_marks);
        fn_ = saved_fn;
        current_item_ = saved_item;
        current_impl_type_ = saved_impl;
        c->declared = t;
    }

    // --- functions -------------------------------------------------------------------------

    void check_fn(Item* f) {
        InModule in(*this, f);
        fn_ = f;
        current_impl_type_ = f->impl_type;
        next_loop_ = 1;
        next_optional_call_ = 1;
        held_iterators_ = 0;
        fn_closure_count_ = 0;
        mut_loop_errors_.clear();
        std::size_t mark = push_env(f);
        visible_.clear();
        scope_marks_.clear();
        loops_.clear();
        push_scope();
        for (Param& p : f->params) {
            if (p.local) declare(p.local);
        }
        Type* body = check_block(f->body, nullptr, BlockUse::fn_body);
        Span end{f->body->span.file, f->body->span.end - 1, f->body->span.end};
        if (f->result_type->kind == TypeKind::never && body->kind != TypeKind::never) {
            error(end, "function " + q(text(f->name)) + " returns `never`, but it can reach its end; end it with `panic`, a "
                       "`loop` without `break`, or a call to another function that returns `never`");
        } else if (returns(f)->kind != TypeKind::unit && !is_bad(f->result_type) && body->kind != TypeKind::never) {
            error(end, "function " + q(text(f->name)) + " can reach its end without returning a value");
        }
        pop_scope();
        pop_env(mark);
        // A generic function is only checked here. Its instances are what's emitted.
        if (f->type_params.empty()) {
            if (!S_.parallel) prog_.fns.push_back(f);
        } else {
            report_unused_params(f, "is never used");
        }
        fn_ = nullptr;
        current_impl_type_ = nullptr;
    }

    // --- scopes and locals -----------------------------------------------------------------

    void push_scope() { scope_marks_.push_back(visible_.size()); }

    void pop_scope() {
        std::size_t mark = scope_marks_.back();
        scope_marks_.pop_back();
        for (std::size_t i = mark; i < visible_.size(); i++) report_unused(visible_[i]);
        visible_.resize(mark);
    }

    void report_unused(Local* l) {
        if (instance_mode_) return;  // the generic definition reported these once
        std::string_view n = text(l->name);
        if (l->is_param) {
            // An interface fixes its functions' parameters, names included, so one impl not using
            // a parameter is fine.
            if (fn_ && fn_->interface_item) return;
            // So is a `@handle` struct's `fn drop(mut self)` (CLX-332).
            if (fn_ && fn_->impl_type && fn_->impl_type->kind == TypeKind::struct_ && drop_of(fn_->impl_type) == fn_) return;
            // One whose type is an error has an error already, such as a closure's parameter that
            // isn't wanted.
            if (!l->used && !l->mutated && !starts_with_underscore(n) && !is_bad(l->type)) {
                if (l->name == n_self_) {
                    error(l->span, "`self` is never used; make " + q(text(fn_->name)) +
                                       " a plain function instead of a method");
                } else {
                    error(l->span, "parameter " + q(n) + " is never used; name it " + q("_" + std::string(n)) +
                                       " if that's intended");
                }
            } else if (l->mode == ParamMode::mut && !l->mutated && !is_bad(l->type) && !(fn_ && fn_->isolate == 7)) {
                // With its type wrong, what changes it wasn't checked. std.plugin's `enter_read`,
                // whose body the emitter writes, empties the box its `mut` state is in when the
                // call panics (CLX-625).
                error(l->span, "parameter " + q(n) + " is `mut` but never changed; take it without `mut`");
            }
            return;
        }
        // A local whose type was an error already has an error, and its uses weren't all checked.
        if (!l->used && !((l->is_loop_var || l->is_part_view) && l->mutated) && !starts_with_underscore(n) && !is_bad(l->type)) {
            error(l->span, q(n) + " is never used");
        } else if (l->is_loop_var && l->mode == ParamMode::mut && !l->mutated && !is_bad(l->type)) {
            error(l->span, q(n) + " never changes an element, so go over them without `mut`");
        } else if (l->is_var && !l->reassigned && !l->mutated) {
            error(l->span, q(n) + " is declared with `var` but never changed; declare it with `let`");
        }
    }

    Local* find_local(Name n) const {
        for (std::size_t i = visible_.size(); i-- > 0;) {
            if (visible_[i]->name == n) return visible_[i];
        }
        return nullptr;
    }

    // Whether `s` is in code an attribute generated (D124).
    bool in_generated(Span s) const { return s.file != 0 && ctx_.sources.file(s.file).generated_at.file != 0; }

    // Whether the module has `n` only through an import an attribute's code wrote, which the
    // module's own code can't see written anywhere.
    bool generated_name(Name n) const {
        if (!scope_->has_generated_imports) return false;
        if (scope_->items.count(n)) return false;
        auto imp = scope_->imports.find(n);
        auto mod = scope_->modules.find(n);
        return (imp != scope_->imports.end() || mod != scope_->modules.end()) &&
               (imp == scope_->imports.end() || imp->second.generated) && (mod == scope_->modules.end() || mod->second.generated);
    }

    // Whether a local or a generic parameter named `n`, declared at `at`, may take a name the
    // module has. Code an attribute generated is checked as part of the module, but neither side
    // can see the other's names: a parameter `text` that `@json` writes can't clash with the
    // module's function `text`, nor a local of the module's with what the generated code
    // imports. Each finds its own name first (CLX-348).
    bool may_hide_module_name(Span at, Name n) const { return in_generated(at) || generated_name(n); }

    // No shadowing (D63): a new local can't take a name that's already visible.
    void declare(Local* l) {
        if (l->name == n_underscore_) return;
        if (instance_mode_) {
            visible_.push_back(l);
            return;
        }
        bool hides = may_hide_module_name(l->span, l->name);
        // After a shadowing error, the hidden name counts as used, so it gets no second error.
        if (Local* prev = find_local(l->name)) {
            error(l->span, q(text(l->name)) + " is already defined; Calx doesn't allow shadowing");
            note(prev->span, "the earlier definition is here");
            prev->used = true;
        } else if (Item* it = hides ? nullptr : find_item(l->name)) {
            error(l->span, q(text(l->name)) + " is already the name of a " + item_kind(it) +
                               "; Calx doesn't allow shadowing");
            note(it->name_span, "it's defined here");
            it->used = true;
        } else if (!hides && shadows_module(l->span, l->name)) {
        } else if (is_builtin_name(l->name)) {
            error(l->span, q(text(l->name)) + " is a built-in name");
        }
        visible_.push_back(l);
    }

    static const char* item_kind(const Item* it) {
        switch (it->kind) {
            case ItemKind::fn: return "function";
            case ItemKind::struct_: return "struct";
            case ItemKind::enum_: return "enum";
            case ItemKind::const_: return "constant";
            case ItemKind::interface: return "interface";
            case ItemKind::type_alias: return "type alias";
            default: return "declaration";
        }
    }

    Local* new_local(Name name, Type* type, Span span, bool is_var) {
        auto* l = ctx_.arena.make<Local>();
        l->name = name;
        l->type = type;
        l->span = span;
        l->is_var = is_var;
        return l;
    }

    // --- blocks and statements -------------------------------------------------------------

    Type* check_block(Block* b, Type* expected, BlockUse use) {
        push_scope();
        std::size_t ties = loop_borrows_.size();  // the arena lists declared here hold their arenas until it ends
        std::size_t held = held_views_.size();    // and each `let p = mut place else` its place (CLX-245)
        int mut_depth = mut_loops_;
        bool diverged = false;
        bool reported = false;
        auto unreachable = [&](Span s) {
            if (diverged && !reported) {
                error(s, "this code is never reached");
                reported = true;
            }
        };
        for (Stmt* s : b->stmts) {
            unreachable(s->span);
            if (check_stmt(s)) diverged = true;
        }
        Type* result = T.unit;
        if (b->tail) {
            unreachable(b->tail->span);
            if (use == BlockUse::value) {
                result = check(b->tail, expected);
            } else {
                Type* t = check_expr_stmt(b->tail, use == BlockUse::fn_body);
                if (t->kind == TypeKind::never) diverged = true;
            }
        }
        if (diverged) result = T.never;
        for (std::size_t i = held; i < held_views_.size(); i++) {
            if (held_views_[i].ok && !is_bad(result)) part_views_changed(held_views_[i].views, held_views_[i].place);
        }
        held_views_.resize(held);
        mut_loops_ = mut_depth;
        loop_borrows_.resize(ties);
        pop_scope();
        return result;
    }

    // An expression on its own line: its value must be `()` (D63).
    Type* check_expr_stmt(Expr* e, bool fn_tail) {
        Type* t;
        switch (e->kind) {
            case ExprKind::if_: t = check_if(e, nullptr, true); break;
            case ExprKind::block: t = check_block(e->block, nullptr, BlockUse::stmt); break;
            case ExprKind::unsafe_block: t = check_unsafe(e, nullptr, true); break;
            case ExprKind::loop: t = check_loop(e, nullptr, true); break;
            case ExprKind::match: t = check_match(e, nullptr, true); break;
            default: t = check(e, nullptr); break;
        }
        e->type = t;
        if (t->kind == TypeKind::unit || t->kind == TypeKind::never || is_bad(t)) return t;
        if (fn_tail && fn_ && t == returns(fn_)) {
            error(e->span, "a function gives back its value with `return`: write `return` before this");
            return T.never;  // so there's no second error about a missing return
        } else {
            error(e->span, "this " + name_of(t) + " value is unused; discard it with `_ = ...` if that's intended");
        }
        return T.error;
    }

    // Returns whether the statement diverges: whether code after it can run.
    bool check_stmt(Stmt* s) {
        switch (s->kind) {
            case StmtKind::let: return check_let(s);
            case StmtKind::assign: check_assign(s); return false;
            case StmtKind::expr: return check_expr_stmt(s->value, false)->kind == TypeKind::never;
            case StmtKind::return_: check_return(s); return true;
            case StmtKind::break_: check_break(s); return true;
            case StmtKind::continue_:
                if (loops_.empty()) error(s->span, closures_.empty() ? "`continue` outside a loop" : "`continue` can't leave a closure");
                else s->loop_id = loops_.back().id;
                return true;
            case StmtKind::while_: check_while(s); return false;
            case StmtKind::for_: check_for(s); return false;
            case StmtKind::fail: check_fail(s); return true;
            case StmtKind::checkout: not_yet(s->span, "`checkout` statements"); return false;
            case StmtKind::item: not_yet(s->span, "nested declarations"); return false;
        }
        return false;
    }

    bool check_let(Stmt* s) {
        Pattern* p = s->pattern;
        bool has_else = s->else_ || s->else_block;
        if (p->kind == PatternKind::wildcard) {
            error(p->span, has_else ? "check for `none` with `if x == none { ... }`" : "write `_ = ...` to discard a value");
            if (s->value) check(s->value, nullptr);
            return false;
        }
        if (p->is_mut) {
            error(p->span, "declare a variable that changes with `var`, not `let mut`");
        }
        if (s->by_mut && !has_else) {
            error(s->value ? s->value->span : p->span,
                  "`let p = mut place` needs an `else`: it matches the place and binds `mut` views of its parts, as "
                  "`if let` does; a pattern that always matches needs no views, so change the parts through the place");
        } else if (s->by_mut && s->is_var) {
            error(p->span, "a `var` owns its value, and `= mut` binds views of a place's parts; write `let p = mut place "
                           "else`, then change them through its names");
            s->is_var = false;  // checked as the `let` it should be, so no other error follows from this one
        }
        // A capitalized name can be a variant (`let Empty = s else return`), unless it's already
        // declared, which gets the clearer error about reusing the name.
        bool plain = p->kind == PatternKind::binding && (!std::isupper(static_cast<unsigned char>(text(p->name)[0])) ||
                                                         resolve_name(p->name).kind != NameKind::none);
        if (has_else || !plain) return check_let_pattern(s);
        Type* declared = s->type ? resolve_type(s->type, unsafe_depth_ > 0, true) : nullptr;
        if (!s->value) {
            error(p->span, "give " + q(text(p->name)) + " a value; Calx has no uninitialized variables");
            Local* l = new_local(p->name, declared ? declared : T.error, p->span, s->is_var);
            l->used = l->reassigned = l->mutated = true;
            s->local = l;
            declare(l);
            return false;
        }
        Expr* saved_let = let_value_;
        let_value_ = s->value;
        if (s->type) expect_written(s->value, s->type);
        Type* t = check(s->value, declared);
        let_value_ = saved_let;
        if (s->by_mut) {
            // `let x = mut place` with no `else`, an error already: the place counts as changed.
            if (Local* r = place_root(s->value)) r->mutated = true;
        }
        Type* local_t = declared ? declared : t;
        if (t->kind == TypeKind::unit) {
            error(s->value->span, "this has no value to bind");
            local_t = T.error;
        }
        if (local_t->kind == TypeKind::never) local_t = T.error;
        Local* l = new_local(p->name, local_t, p->span, s->is_var);
        s->local = l;
        declare(l);
        if (local_t->arena_list) tie(s, l);
        return t->kind == TypeKind::never;
    }

    // D114: an arena list is made in a `let` of its own, from an arena that's a place, and holds
    // that place until the block ends, so the arena can't be reset, changed or moved under it.
    void tie(Stmt* s, Local* l) {
        Expr* v = s->value;
        if (v->kind == ExprKind::array_lit) {
            error(v->span, "an `ArenaList` starts empty: make it with an arena's `list()`, as in `var xs = a.list<i32>()`, "
                           "then push");
            return;
        }
        if (v->kind != ExprKind::call || v->bmethod != BMethod::arena_list) {
            if (!is_bad(v->type)) {
                error(v->span, "an `ArenaList` is made by an arena's `list()`, in a `let` of its own; it can't move from "
                               "anywhere else, so pass it on as a view or `mut`");
            }
            return;
        }
        Expr* arena = v->callee->lhs;
        if (Local* root = place_root(arena)) loop_borrows_.push_back({root, field_path(arena), arena, false, l});
    }

    // `let p = e`, where `p` is more than a name, and `let p = e else <leave>`.
    bool check_let_pattern(Stmt* s) {
        Pattern* p = s->pattern;
        bool has_else = s->else_ || s->else_block;
        Type* declared = s->type ? resolve_type(s->type) : nullptr;
        if (!s->value) {
            error(p->span, "give the pattern a value: `let ... = value`");
            return false;
        }
        Type* vt;
        if (has_else) find_at_ = s->value;
        if (has_else && declared && !is_bad(declared)) {
            // The type given is the pattern's: the optional's value, for an optional.
            vt = handled(s->value);
            if (!is_bad(vt) && vt != declared && !(vt->kind == TypeKind::optional && vt->elem == declared)) {
                error(s->value->span, "expected " + name_of(declared) + " or " + name_of(T.optional_of(declared)) +
                                          ", found " + name_of(vt));
                vt = T.error;
            }
        } else {
            if (s->type) expect_written(s->value, s->type);
            vt = has_else ? handled(s->value, declared) : check(s->value, declared);
        }
        find_at_ = nullptr;
        if (vt->kind == TypeKind::never) vt = T.error;
        if (vt->kind == TypeKind::unit) {
            error(s->value->span, "this has no value to bind");
            vt = T.error;
        }
        Type* pt = vt;
        if (has_else && vt->kind == TypeKind::optional) {
            s->let_unwraps = true;
            pt = vt->elem;
            if (reject_optional_pattern(p, "`let x = opt else` already unwraps the optional; match its value directly")) {
                pt = T.error;  // its names are declared without another error
            }
        }
        // The `else` can't see the pattern's names, so it's checked first.
        if (has_else) {
            Type* et = s->else_block ? check_block(s->else_block, nullptr, BlockUse::stmt) : check_expr_stmt(s->else_, false);
            if (et->kind != TypeKind::never && !is_bad(et)) {
                Span es = s->else_block ? s->else_block->span : s->else_->span;
                error(es, "the `else` of `let ... else` must leave: `return`, `break`, `continue` or a panic");
            }
        }
        // `let p = mut place else` (CLX-245): the names are `mut` views of the place's parts, which
        // nothing else reaches until the block ends.
        const char* what = "let ... = mut";
        Local* root = s->by_mut && !is_bad(vt) ? part_view_place(s->value, what) : nullptr;
        PartViews views{what, {}};
        if (s->by_mut) part_views_ = &views;
        pattern_var_ = s->is_var;
        bool ok = check_pattern(p, pt);
        pattern_var_ = false;
        part_views_ = nullptr;
        if (root) {
            hold_part_views(root, s->value, what);
            held_views_.push_back({std::move(views), s->value, ok && !is_bad(pt)});
        }
        if (p->kind == PatternKind::binding) s->local = p->local;
        if (!ok || is_bad(pt)) return false;
        std::string missing;
        bool all = irrefutable(p, pt, &missing);
        if (!has_else && !all) {
            error(p->span, "this pattern doesn't match every " + name_of(pt) + ", such as " + q(missing) +
                               "; add `else` to leave when it doesn't");
        } else if (has_else && all && !s->let_unwraps) {
            error(p->span, "this pattern matches every " + name_of(pt) + "; remove the `else`");
        }
        return false;
    }

    // `some(x)` and `none` in a pattern that already unwraps an optional.
    bool reject_optional_pattern(Pattern* p, const char* msg) {
        bool some = p->kind == PatternKind::variant && p->path.parts.size() == 1 && text(p->path.parts[0]) == "some";
        if (some || p->kind == PatternKind::none) error(p->span, msg);
        return some || p->kind == PatternKind::none;
    }

    // `_ = e` discards; anything else assigns to a place.
    void check_assign(Stmt* s) {
        Expr* target = s->target;
        if (!s->compound && target->kind == ExprKind::name && target->path.parts[0] == n_underscore_) {
            Type* t = check(s->value, nullptr);
            if (t->kind == TypeKind::unit) error(s->value->span, "there's no value here to discard");
            return;
        }
        // A copy of the place, read again if `a op= b` turns out to call an operator interface.
        Expr* reread = s->compound && (operator_index(s->op) >= 0 || target->kind == ExprKind::index) ? copy_place(target) : nullptr;
        Local* root = nullptr;
        Type* tt;
        if (target->kind == ExprKind::index) {
            // `a[k] = v` on a struct, an enum or a type parameter calls `SetIndex` (CLX-72).
            Type* base = check_place(target->lhs, &root);
            if (operator_type(base) && !target->box_value) {
                index_assign(s, base, reread);
                return;
            }
            tt = target->type = index_type(target, base);
        } else {
            tt = check_place(target, &root);
        }
        bool whole = target->kind == ExprKind::name || target->kind == ExprKind::self;
        if (tt->arena_list) {
            error(target->span, "an `ArenaList` can't be assigned to, since it stays with the arena it was made from; "
                                "empty it with `clear()`, or make another in a `let`");
            check(s->value, nullptr);
            return;
        }
        if (root) require_writable(target, root, whole);
        if (!s->compound) {
            check(s->value, is_bad(tt) ? nullptr : tt);
            return;
        }
        if (is_bad(tt)) {
            check(s->value, nullptr);
            return;
        }
        // On a struct, an enum or a type parameter, `a += b` is `a = a + b`, through `Add` (CLX-143).
        // The place is read again, so it can't hold a call, which would run twice.
        if (operator_index(s->op) >= 0 && operator_type(tt)) {
            if (!reread) {
                error(target->span, q(std::string(op_text(s->op)) + "=") + " on " + a_type(tt) + " reads the place and then " +
                                        "sets it, so the place can't hold a call, which would run twice; keep the call's " +
                                        "result in a variable first");
                if (root) root->used = true;  // one error is enough
                check(s->value, nullptr);
                return;
            }
            Expr* b = ctx_.arena.make<Expr>();
            b->kind = ExprKind::binary;
            b->op = s->op;
            b->span = s->span;
            b->lhs = reread;
            b->rhs = s->value;
            s->value = b;
            s->compound = false;
            check(s->value, tt);
            return;
        }
        // `a op= b` is `a = a op b`, with the same rules.
        Type* vt = check(s->value, is_shift(s->op) ? nullptr : tt);
        // `x += 1` doesn't count as reading `x`: a counter nobody reads is unused.
        check_operands(s->op, s->span, tt, vt, s->value);
    }

    static bool is_shift(Op op) { return op == Op::shl || op == Op::shr || op == Op::ushr; }

    // --- `Index` and `SetIndex` (CLX-72) ------------------------------------------------------
    //
    // `a[k]` on a struct, an enum or a type parameter is `a.index(k)`, a call of the `Index<K>`
    // it implements for `k`'s type, which gives a value, its `Value`. `a[k] = v` is
    // `a.set_index(k, v)`, through `SetIndex<K, V>`, and `a[k] += v` reads and then sets. Both
    // become calls, as the operators do, so the passes after this see calls.

    bool indexing(const Item* iface) const {
        return iface && (iface_root(iface) == index_iface_ || iface_root(iface) == set_index_iface_);
    }

    // `e` as a call of the method `name` of `iface` on `recv`, with `args`.
    Expr* method_call_expr(Expr* e, Expr* recv, Name name, Item* iface, const std::vector<Expr*>& args) {
        Expr* f = ctx_.arena.make<Expr>();
        f->kind = ExprKind::field;
        f->span = e->span;
        f->lhs = recv;
        f->member = name;
        e->kind = ExprKind::call;
        e->from_index = true;
        e->callee = f;
        e->lhs = e->rhs = nullptr;
        std::vector<Arg> as;
        for (Expr* x : args) {
            Arg a;
            a.value = x;
            a.span = x->span;
            as.push_back(a);
        }
        e->args = ctx_.arena.copy(as);
        e->add(ctx_.arena).only_interface = iface;
        return e;
    }

    Type* index_call(Expr* e, Type* t, Type* expected) {
        Expr* recv = e->lhs;
        method_call_expr(e, recv, n_index_, index_iface_, {e->rhs});
        Member mem = lookup(t, n_index_, index_iface_);
        if (!mem.fn) {
            error(e->span, t->kind == TypeKind::param
                               ? name_of(t) + " can't be indexed; give it a bound that can, such as " + q(std::string(t->name) + ": Index<usize>")
                               : name_of(t) + " can't be indexed; implement " + q("Index<K>") + " for it, where `K` is the type of the index");
            check_args(e);
            return T.error;
        }
        if (t->kind == TypeKind::param && !mem.ambiguous) e->add(ctx_.arena).only_interface = mem.iface;
        use_item(mem.fn);
        return fn_call(e, mem.fn, recv, expected, std::move(mem.s), {});
    }

    void index_assign(Stmt* s, Type* t, Expr* reread) {
        Expr* target = s->target;
        Expr* value = s->value;
        if (s->compound) {
            if (!reread) {
                error(target->span, q(place_text(target) + " " + std::string(op_text(s->op)) + "=") + " reads " + q(place_text(target)) +
                                        " through `Index` and then sets it through `SetIndex`, so its key can't be a call, which " +
                                        "would run twice; keep the key in a variable first");
                check(target->rhs, nullptr);
                check(value, nullptr);
                return;
            }
            Expr* b = ctx_.arena.make<Expr>();
            b->kind = ExprKind::binary;
            b->op = s->op;
            b->span = s->span;
            b->lhs = reread;
            b->rhs = value;
            value = b;
        }
        Expr* call = ctx_.arena.make<Expr>();
        call->span = target->span;
        Expr* recv = target->lhs;
        method_call_expr(call, recv, n_set_index_, set_index_iface_, {target->rhs, value});
        s->kind = StmtKind::expr;
        s->value = call;
        s->target = nullptr;
        s->compound = false;
        Member mem = lookup(t, n_set_index_, set_index_iface_);
        if (!mem.fn) {
            error(target->span, t->kind == TypeKind::param
                                    ? name_of(t) + " can't be set by index; give it a bound that can, such as " +
                                          q(std::string(t->name) + ": SetIndex<usize, i32>")
                                    : name_of(t) + " can't be set by index; implement " + q("SetIndex<K, V>") +
                                          " for it, where `K` is the type of the index and `V` of the value");
            check_args(call);
            return;
        }
        if (t->kind == TypeKind::param && !mem.ambiguous) call->add(ctx_.arena).only_interface = mem.iface;
        use_item(mem.fn);
        call->type = fn_call(call, mem.fn, recv, nullptr, std::move(mem.s), {});
    }

    // An unchecked copy of a place such as `a.b[i]`, to read it as well as set it, or null if
    // reading it again could do something: an index that's more than a variable, a field of one,
    // or a literal.
    Expr* copy_place(const Expr* e) {
        switch (e->kind) {
            case ExprKind::name:
            case ExprKind::self:
            case ExprKind::int_lit:
                return ctx_.arena.make<Expr>(*e, ctx_.arena);
            case ExprKind::field: {
                Expr* base = copy_place(e->lhs);
                if (!base) return nullptr;
                Expr* c = ctx_.arena.make<Expr>(*e, ctx_.arena);
                c->lhs = base;
                return c;
            }
            case ExprKind::index: {
                Expr* base = copy_place(e->lhs);
                Expr* i = e->rhs ? copy_place(e->rhs) : nullptr;
                if (!base || !i) return nullptr;
                Expr* c = ctx_.arena.make<Expr>(*e, ctx_.arena);
                c->lhs = base;
                c->rhs = i;
                return c;
            }
            default:
                return nullptr;
        }
    }

    // The type of an assignment's target, without counting it as a read.
    Type* check_place(Expr* e, Local** root) {
        switch (e->kind) {
            case ExprKind::name:
            case ExprKind::self: {
                Name n = e->kind == ExprKind::self ? n_self_ : e->path.parts[0];
                Local* l = find_local(n);
                if (!l) {
                    Type* t = check(e, nullptr);
                    if (!is_bad(t)) error(e->span, "can't assign to " + q(text(n)) + ": it isn't a variable");
                    return T.error;
                }
                e->ref = Ref::local;
                e->local = l;
                e->type = l->type;
                *root = l;
                note_capture(l);
                return l->type;
            }
            case ExprKind::field: {
                Type* base = check_place(e->lhs, root);
                return e->type = field_type(e, base);
            }
            case ExprKind::index: {
                Type* base = check_place(e->lhs, root);
                if (operator_type(base) && !e->box_value) {
                    check(e->rhs, nullptr);
                    error(e->span, q(place_text(e)) + " on " + a_type(base) + " is a value its `Index` gives, so a part of it "
                                   "can't be set; set the whole of it with " + q(place_text(e) + " = ...") + ", through `SetIndex`");
                    return e->type = T.error;
                }
                return e->type = index_type(e, base);
            }
            case ExprKind::slice: {
                Type* t = check(e, nullptr);
                if (is_bad(t)) return T.error;
                if (t->kind == TypeKind::list) {
                    error(e->span, "a slice of a list is a new list, so changing it wouldn't change this one; change the "
                                   "elements by index: `xs[i] = ...`");
                } else {
                    error(e->span, "a part of a text can't be changed where it is; build a new `String` from the parts");
                }
                return T.error;
            }
            default:
                if (!is_bad(check(e, nullptr))) error(e->span, "can't assign to this expression");
                return T.error;
        }
    }

    // Checks that the place rooted at `l` can be changed, and records that it was.
    void require_writable(Expr* place, Local* l, bool whole) {
        // It's changed where it is, so the rest is checked as for the code around the closures.
        if (captured(l) && !change_capture(l, place)) {
            if (isolate_captures(l)) {
                error(place->span, "a closure given to `isolate` can't change " + q(text(l->name)) + ", which is outside it: a panic "
                                   "could leave it half changed; build the value in the closure and give it back, or move it in "
                                   "with `isolate_owned`");
                l->used = l->mutated = true;
                return;
            }
            error(place->span, "a closure reads what it captures where it is, so it can't change " + q(text(l->name)) +
                                   " unless it's passed to a parameter with an `FnMut` bound; change a copy in its body, "
                                   "or use a `for` loop");
            l->used = l->mutated = true;
            return;
        }
        for (const Expr* p = place; p->kind == ExprKind::field || p->kind == ExprKind::index || p->kind == ExprKind::unwrap; p = p->lhs) {
            if (p->kind == ExprKind::index && p->box_value && p->lhs->type && p->lhs->type->shared) {
                error(place->span, q(place_text(place)) + " can't be changed: every copy of " + q(place_text(p->lhs)) +
                                       " reads the one value it shares, so nothing changes it; change a copy, " +
                                       q(place_text(p) + ".copy()") + ", and share that");
                l->used = l->mutated = true;
                return;
            }
        }
        const LoopBorrow* b = loop_conflict(place, l);
        if (b && b->exclusive) {
            // Not a write for a `parallel for` either: the one error is that it's used at all.
            mut_loop_error(place, b);
            l->used = l->mutated = true;
            return;
        }
        // A change that a `for` loop doesn't allow isn't also an error for a `parallel for`.
        for (ParLoop& p : par_) {
            if (!b && p.outer.count(l)) p.writes.insert(place);
        }
        std::string_view n = text(l->name);
        // After an error, count the write anyway, so the same variable gets no second error.
        if (b) {
            std::string what = b->path.empty() ? std::string(n) : place_text(place);
            std::string over = b->path.empty() ? what : place_text(b->place);
            if (b->tie) {
                error(place->span, q(place_text(place)) + " can't be changed while " + q(text(b->tie->name)) +
                                       " holds memory from " + (over == what ? "it" : q(over)) +
                                       "; reset or change the arena after the block that declares " + q(text(b->tie->name)));
            } else if (b->shown) {
                error(place->span, q(place_text(place)) + " can't be changed after " + q("{" + place_text(b->place) + "}") +
                                       " in the same string, which shows it as it is once every part is worked out; work this part out first, into a variable");
            } else {
                error(place->span, q(what) + " can't be changed while a `for` loop goes over " + (over == what ? "it" : q(over)));
            }
            l->used = l->mutated = true;
            return;
        }
        if (l->is_param) {
            if (l->mode == ParamMode::own) {
                if (whole) l->reassigned = true;
                else l->mutated = true;
                return;
            }
            if (l->mode != ParamMode::mut) {
                error(place->span, "parameter " + q(n) + " can't be changed; take it as `mut` to change it");
                l->used = true;
                return;
            }
            l->mutated = true;
            return;
        }
        if (l->is_loop_var && l->mode == ParamMode::mut) {
            l->mutated = true;  // `for x in mut xs`: a view of each element
            return;
        }
        if (l->is_part_view) {
            l->mutated = true;  // `match mut place`: a view of a part of it (CLX-233)
            return;
        }
        if (l->is_loop_var) {
            error(place->span, "the loop variable " + q(n) + " can't be changed; copy it into a `var`, or change the "
                                   "elements with " + q("for " + std::string(n) + " in mut ..."));
            l->used = true;
            return;
        }
        if (!l->is_var && optional_call_ && !n.empty() && n[0] == '?') {
            // `a?.m()`'s value, which `m` would change (CLX-282).
            Expr* call = optional_call_->block->tail;
            std::string m(text(call->callee->member));
            std::string where = place_root(optional_call_->cond) ? place_text(optional_call_->cond) : "x";
            error(place->span, "`?." + m + "()` changes the value, and `?.` only looks at it or takes it; change it where it is with " +
                                   q("if let v = mut " + where + " { v." + m + "(...) }"));
            l->used = true;
            return;
        }
        if (!l->is_var) {
            error(place->span, q(n) + " can't be changed; declare it with `var` to change it");
            note(l->span, q(n) + " is declared here");
            l->used = true;
            return;
        }
        if (whole) l->reassigned = true;
        else l->mutated = true;
    }

    // A place a `for` loop goes over: its root variable, and the fields to it. A string's `{...}`
    // part that's a place keeps it the same way for the parts after it, since the string is made
    // once they're all worked out (`shown`).
    struct LoopBorrow {
        const Local* root;
        std::vector<std::uint32_t> path;
        const Expr* place;
        bool shown = false;
        const Local* tie = nullptr;  // an arena list made from `place`, which holds it until its block ends (D114)
        bool exclusive = false;      // `for x in mut place`: nothing else reaches it, to read or change
        const Local* by = nullptr;   // that loop's variable
        const char* by_match = nullptr;  // `match mut place`'s arm, or `if let p = mut place`'s block (CLX-233)
    };

    // CLX-233: the names a `match mut` or `if let ... = mut` pattern binds.
    struct PartViews {
        const char* what;  // `match mut`, or what the `let` is
        std::vector<Local*> names;
    };

    // Using a place that a `for ... in mut` loop changes: one error for each place, which a
    // place both read and changed would otherwise get twice.
    void mut_loop_error(const Expr* place, const LoopBorrow* b) {
        std::uint64_t key = std::uint64_t(place->span.file) << 32 | place->span.begin;
        if (!mut_loop_errors_.insert(key).second) return;
        std::string over = place_text(b->place);
        std::string what = place_text(place);
        if (b->by_match) {
            error(place->span, q(what) + " can't be used while " + q(b->by_match) + " changes " +
                                   (what == over ? "it" : q(over)) + "; reach it through the names the pattern binds");
            return;
        }
        error(place->span, q(what) + " can't be used while a `for ... in mut` loop changes " +
                               (what == over ? "its elements" : "the elements of " + q(over)) +
                               (b->by ? "; reach them through " + q(text(b->by->name)) : std::string()));
    }

    // Reading a place inside a `for ... in mut` loop over it, or over a place it holds or that holds it.
    void check_exclusive(const Expr* e) {
        if (e->kind != ExprKind::name && e->kind != ExprKind::self && e->kind != ExprKind::field &&
            e->kind != ExprKind::index) {
            return;
        }
        Local* root = place_root(const_cast<Expr*>(e));
        if (!root) return;
        std::vector<std::uint32_t> path = field_path(e);
        for (const LoopBorrow& b : loop_borrows_) {
            if (!b.exclusive || b.root != root) continue;
            std::size_t n = std::min(path.size(), b.path.size());
            if (!std::equal(path.begin(), path.begin() + static_cast<std::ptrdiff_t>(n), b.path.begin())) continue;
            mut_loop_error(e, &b);
            return;
        }
    }

    // The fields from a place's root to its first index: `p.a.b` is a then b, `p.a[i].b` is a. What
    // an index reaches can't be told apart from what another index reaches, so a path ends there.
    static std::vector<std::uint32_t> field_path(const Expr* e) {
        std::vector<std::uint32_t> path;
        for (; e->kind == ExprKind::field || e->kind == ExprKind::index; e = e->lhs) {
            if (e->kind == ExprKind::index) path.clear();
            else path.push_back(e->field_index);
        }
        std::reverse(path.begin(), path.end());
        return path;
    }

    // The loop over a place that a change to `place`, rooted at `l`, would change: the loop goes over
    // `place` or a place inside it, or `place` is inside what the loop goes over. A loop over `p.a`
    // lets the body change `p.b`.
    const LoopBorrow* loop_conflict(const Expr* place, const Local* l) const {
        std::vector<std::uint32_t> path;
        bool have = false;
        for (const LoopBorrow& b : loop_borrows_) {
            if (b.root != l) continue;
            if (!have) {
                path = field_path(place);
                have = true;
            }
            std::size_t n = std::min(path.size(), b.path.size());
            if (std::equal(path.begin(), path.begin() + static_cast<std::ptrdiff_t>(n), b.path.begin())) return &b;
        }
        return nullptr;
    }

    // How a place is written, for messages: `p.name`, `xs[...]`.
    std::string place_text(const Expr* e) const {
        switch (e->kind) {
            case ExprKind::name: return std::string(text(e->path.parts[0]));
            case ExprKind::self: return "self";
            case ExprKind::field:
                return place_text(e->lhs) + "." + (e->is_tuple_index ? std::to_string(e->parts->tuple_index) : std::string(text(e->member)));
            case ExprKind::index: return place_text(e->lhs) + (e->box_value ? ".value" : e->map_find ? ".find(...)" : "[...]");
            default: return "...";
        }
    }

    // The root variable of a place such as `a.b[i].c`, or null if the expression isn't one.
    static Local* place_root(Expr* e) {
        while (true) {
            if (e->kind == ExprKind::name || e->kind == ExprKind::self) return e->ref == Ref::local ? e->local : nullptr;
            if (e->kind == ExprKind::field || e->kind == ExprKind::index) {
                e = e->lhs;
                continue;
            }
            return nullptr;
        }
    }

    void check_return(Stmt* s) {
        if (!closures_.empty()) {
            error(s->span, "`return` would leave the function around the closure; a closure gives back the value its "
                           "body ends with");
            if (s->value) check(s->value, nullptr);
            return;
        }
        if (!par_.empty()) {
            error(s->span, "a `parallel for` runs every iteration, so its body can't `return`; end an iteration early with `continue`");
        }
        Type* want = returns(fn_);
        if (want->kind == TypeKind::never) {
            if (s->value) check(s->value, nullptr);
            error(s->span, "function " + q(text(fn_->name)) + " returns `never`, so it can't `return`");
            return;
        }
        if (!s->value) {
            if (want->kind != TypeKind::unit && !is_bad(want)) {
                error(s->span, "function " + q(text(fn_->name)) + " must return " + a_type(want));
            }
            return;
        }
        if (want->kind == TypeKind::unit) {
            Type* got = check(s->value, nullptr);
            // An instance of a generic function whose result is `()` gives back what a call of the
            // same type gives, nothing, as `return f()` does for a closure that gives nothing.
            if (fn_->origin && (got->kind == TypeKind::unit || is_bad(got))) return;
            error(s->value->span, "function " + q(text(fn_->name)) + " doesn't return a value");
            return;
        }
        if (fn_->result) expect_written(s->value, fn_->result);
        check(s->value, want);
    }

    // `fail e`: returns the error `e` from a function that can fail.
    void check_fail(Stmt* s) {
        if (!closures_.empty()) {
            error(s->span, "a closure can't fail yet; handle the error in its body, with `match` or `!`");
            if (s->value) check(s->value, nullptr);
            return;
        }
        if (!par_.empty()) {
            error(s->span, "a `parallel for` runs every iteration, so its body can't `fail`; keep each iteration's error in "
                           "an element of its own, such as `errors[k]`");
        }
        Type* rt = fn_->result_type;
        if (!rt->is_result) {
            check(s->value, nullptr);
            if (!is_bad(rt)) {
                error(s->span, "`fail` returns an error, but " + q(text(fn_->name)) +
                                   " can't fail; declare what it fails with after `!`, as in `fn parse(s: str) -> i32 ! ParseError`");
            }
            return;
        }
        Type* want = err_type(rt);
        s->convert = nullptr;
        // In a function that fails with `Error`, anything that can be shown fails as one: `fail "no
        // port {p}"`.
        if (want == error_type() && !is_bad(want)) {
            Type* t = check(s->value, s->value->kind == ExprKind::string_lit ? T.string : nullptr);
            if (!is_bad(t) && t != want) s->convert = to_error(t, s->value->span);
            return;
        }
        check(s->value, want);
    }

    void check_break(Stmt* s) {
        if (loops_.empty()) {
            error(s->span, closures_.empty() ? "`break` outside a loop" : "`break` can't leave a closure");
            if (s->value) check(s->value, nullptr);
            return;
        }
        LoopCtx& loop = loops_.back();
        s->loop_id = loop.id;
        loop.has_break = true;
        if (loop.parallel) {
            error(s->span, "a `parallel for` runs every iteration, so it can't `break`; end an iteration early with `continue`");
        }
        if (!s->value) {
            if (loop.is_loop && !loop.stmt) {
                Type* want = loop.break_type ? loop.break_type : loop.expected;
                if (want && want->kind != TypeKind::unit) error(s->span, "this `break` needs a value");
                if (!loop.break_type) loop.break_type = T.unit;
            }
            return;
        }
        if (!loop.is_loop) {
            error(s->value->span, "only `loop` can break with a value");
            check(s->value, nullptr);
            return;
        }
        if (loop.stmt) {
            check(s->value, nullptr);
            error(s->value->span, "this loop's value is unused, so `break` can't carry one");
            return;
        }
        Type* want = loop.break_type ? loop.break_type : loop.expected;
        Type* t = check(s->value, want);
        if (!loop.break_type && t->kind != TypeKind::never) loop.break_type = want ? want : t;
    }

    void check_while(Stmt* s) {
        check_condition(s->cond);
        if (s->cond->kind == ExprKind::bool_lit && s->cond->bool_value) {
            error(s->cond->span, "write `loop` for a loop that only ends with `break`");
        }
        push_loop(false, false, nullptr);
        s->loop_id = loops_.back().id;
        check_block(s->body, nullptr, BlockUse::stmt);
        loops_.pop_back();
    }

    void check_for(Stmt* s) {
        if (s->pool) check_pool(s->pool);
        Pattern* p = s->pattern;
        s->written = s->value;
        peel_adaptors(s);
        Expr* it = s->value;
        bool par = s->is_parallel;
        bool by_mut = s->iter_mut;
        if (by_mut && it->kind == ExprKind::range) {
            error(it->span, "a range's numbers can't be changed; `for x in mut` goes over the elements of a list, an array "
                            "or a deque");
            by_mut = false;
        }
        Type* elem = T.error;
        Local* borrowed = nullptr;
        Expr* over = it;
        Expr* literal_range = nullptr;
        if (it->kind == ExprKind::range) {
            if (!it->lhs || !it->rhs) {
                error(it->span, "a `for` loop's range needs both ends");
            } else {
                Type* t = check_pair(it->lhs, it->rhs, nullptr);
                if (!is_bad(t) && !is_int(t)) {
                    error(it->span, "a range goes over integers, not " + name_of(t));
                } else {
                    elem = t;
                    if (t == T.i32 && is_untyped_literal(it->lhs) && is_untyped_literal(it->rhs)) literal_range = it;
                }
            }
            it->type = elem;
        } else {
            for_iter_ = it;
            Type* t = check(it, nullptr);
            for_iter_ = nullptr;
            if (it->kind == ExprKind::call && it->bmethod == BMethod::values && !is_bad(t) && t->kind == TypeKind::map) {
                // `for v in m.values()`: the loop goes over `m`, and gives each value alone, which
                // `in mut` changes where it is (CLX-71).
                s->value = it->callee->lhs;
                s->map_values = true;
                elem = t->elem;
                over = s->value;
                borrowed = place_root(s->value);
            } else if (it->kind == ExprKind::call && it->bmethod == BMethod::range && !is_bad(t)) {
                // `for (k, v) in m.range(a..b)`: the loop goes over `m`, from `a` (D112).
                s->range_of = it->args[0].value;
                elem = t->kind == TypeKind::map ? t->entry : t->elem;
                s->value = it->callee->lhs;
                over = s->value;
                borrowed = place_root(s->value);
            } else if (it->kind == ExprKind::call && (it->bmethod == BMethod::runes || it->bmethod == BMethod::chars) && !is_bad(t)) {
                // `for r in s.runes()`: the loop decodes the text as it goes, so it goes over `s`.
                s->text_iter = it->bmethod;
                elem = it->bmethod == BMethod::runes ? T.rune : T.char_;
                s->value = it->callee->lhs;
                over = s->value;
                borrowed = place_root(s->value);
            } else if (it->kind == ExprKind::call && it->call == CallKind::builtin_method && it->bmethod == BMethod::to_bytes &&
                       it->callee->lhs->type &&
                       (it->callee->lhs->type->kind == TypeKind::string || it->callee->lhs->type->kind == TypeKind::str) &&
                       !is_bad(t)) {
                // `for b in s.to_bytes()`: the loop reads the text's bytes where they are, with no
                // list made and nothing copied, so it goes over `s` (CLX-307).
                s->text_iter = BMethod::to_bytes;
                elem = T.u8;
                s->value = it->callee->lhs;
                over = s->value;
                borrowed = place_root(s->value);
            } else if (it->kind == ExprKind::call && it->call == CallKind::builtin_method &&
                       (it->bmethod == BMethod::split || it->bmethod == BMethod::lines || it->bmethod == BMethod::split_whitespace) &&
                       !is_bad(t)) {
                // `for part in s.split(sep)`: each part is a view of `s`'s bytes, found as the loop
                // goes, with no list made and nothing copied, so the loop goes over `s`. The parts
                // are `String`s the loop looks at, as a list's elements are, whether `s` is a
                // `String` or a `str`, as they are in the list `split` gives.
                s->text_iter = it->bmethod;
                if (it->bmethod == BMethod::split) s->text_sep = it->args[0].value;
                s->value = it->callee->lhs;
                elem = T.string;
                over = s->value;
                borrowed = place_root(s->value);
            } else if (Type* item = iterated(t, it->span)) {
                elem = iterator_loop(s, t, item, by_mut, par);
            } else if (t->boxed) {
                by_mut = false;
                error(it->span, "a `for` loop doesn't go over a " + box_word(t) + ", which holds one value: " + q(place_text(it) + ".value"));
            } else if (t->kind == TypeKind::array || t->kind == TypeKind::list || t->kind == TypeKind::deque || t->kind == TypeKind::set ||
                       t->kind == TypeKind::slot_map) {
                // A slot map's values, in the order of their slots.
                elem = t->elem;
                borrowed = place_root(it);
            } else if (t->kind == TypeKind::map) {
                // Each key and its value, as a tuple of views: `for (k, v) in m`.
                elem = t->entry;
                borrowed = place_root(it);
            } else if (!is_bad(t)) {
                by_mut = false;
                error(it->span, "a `for` loop goes over a range, an array, a list, a map, a set or a slot map, not " + name_of(t) +
                                    (t->kind == TypeKind::string || t->kind == TypeKind::str
                                         ? "; go over its runes with " + q("s.runes()") + ", or its UTF-16 units with " + q("s.chars()")
                                         : std::string()));
            }
        }
        Local* zip_root = nullptr;
        if (s->rev || s->enumerate || s->zip_with || s->step) elem = adapt_loop(s, elem, by_mut, par, zip_root);
        if (by_mut && !is_bad(it->type)) by_mut = mut_loop_over(s, borrowed);
        bool elements = par && it->kind != ExprKind::range;
        if (elements && !is_bad(it->type)) {
            TypeKind k = it->type->kind;
            bool table = k == TypeKind::map || k == TypeKind::set;
            if (table && it->type->table == TableKind::sorted && !s->range_of) {
                // Its keys are in a tree's leaves, which can't be split among threads without a
                // walk along them first.
                error(s->value->span, "a `parallel for` doesn't go over a sorted table, whose keys are in a tree; go over it "
                                      "with `for`, or put what each iteration needs in a list and go over that");
                par = elements = false;
            } else if (s->range_of || s->text_iter != BMethod::none ||
                       (k != TypeKind::list && k != TypeKind::array && k != TypeKind::slot_map && !table)) {
                error(s->value->span, "a `parallel for` goes over a range of indexes, such as " + q("0..xs.len()") +
                                          ", or the elements of a list, an array, a slot map, a map or a set, not " +
                                          (s->range_of ? std::string("a part of a sorted table")
                                           : s->text_iter != BMethod::none ? "the text's " + text_iter_name(s->text_iter)
                                                                           : a_type(it->type)));
                par = elements = false;
            }
        }
        s->elem_type = elem;
        std::size_t outer = visible_.size();
        push_scope();
        if (p->kind == PatternKind::binding) {
            if (p->is_mut) {
                error(p->span, "a `for` loop's variable can't be `mut`; to change the elements, write " +
                                   q("for " + std::string(text(p->name)) + " in mut ...") + ", or copy it into a `var`");
            }
            Local* l = new_local(p->name, elem, p->span, false);
            l->is_loop_var = true;
            l->literal_range = literal_range;
            if (s->iter_mut) {
                // A view of each element, which the body changes it through (D116). It stays one
                // when what the loop goes over is wrong, so changing it isn't a second error.
                l->is_view = true;
                l->mode = ParamMode::mut;
                if (!by_mut) l->mutated = true;  // and isn't told to go without `mut`
            }
            s->local = l;
            declare(l);
        } else if (by_mut) {
            error(p->span, p->kind == PatternKind::wildcard
                               ? "`for _ in mut` changes nothing; go over the elements without `mut`"
                               : "a `for ... in mut` loop's variable is one name, a view of each element; take it apart in the body");
            if (p->kind != PatternKind::wildcard) check_pattern(p, T.error);  // its names, quietly
        } else if (p->kind != PatternKind::wildcard) {
            if (check_pattern(p, elem) && !is_bad(elem)) {
                std::string missing;
                if (!irrefutable(p, elem, &missing)) {
                    error(p->span, "a `for` loop's pattern must match every element, but this one misses " + q(missing));
                } else if (s->iter_next && !names_owned_parts(p, elem)) {
                    error(p->span, "a loop over an iterator owns each value, so its pattern can't leave out a part that "
                                   "owns memory; give the part a name, as in `_rest`, or take the value apart in the body");
                }
            }
        }
        push_loop(false, false, nullptr);
        s->loop_id = loops_.back().id;
        loops_.back().parallel = par;
        if (par) {
            ParLoop pl;
            pl.s = s;
            (elements ? pl.element : pl.index) = s->local;
            pl.outer.insert(visible_.begin(), visible_.begin() + static_cast<std::ptrdiff_t>(outer));
            par_.push_back(std::move(pl));
        }
        if (borrowed) loop_borrows_.push_back({borrowed, field_path(over), over, false, nullptr, by_mut, by_mut ? s->local : nullptr});
        if (zip_root) loop_borrows_.push_back({zip_root, field_path(s->zip_with), s->zip_with, false, nullptr, false, nullptr});
        if (borrowed && by_mut) mut_loops_++;
        check_block(s->body, nullptr, BlockUse::stmt);
        if (borrowed && by_mut) mut_loops_--;
        if (zip_root) loop_borrows_.pop_back();
        if (borrowed) loop_borrows_.pop_back();
        loops_.pop_back();
        if (par) {
            ParLoop pl = std::move(par_.back());
            par_.pop_back();
            par_check(pl);
        }
        pop_scope();
    }

    // What a loop over `t` gets from it, when `t` is an `Iterator<T>`: `T`, or null (CLX-101).
    Type* iterated(Type* t, Span at) {
        if (!iterator_iface_ || is_bad(t)) return nullptr;
        std::vector<Type*> found;
        if (t->kind == TypeKind::param) {
            for (Item* b : t->bounds) {
                if (iface_root(b) == iterator_iface_ && !b->type_args.empty()) found.push_back(b->type_args[0]);
            }
        } else if (auto it = impls_by_head_.find(head(t)); it != impls_by_head_.end()) {
            for (ImplInfo* info : it->second) {
                if (!info->iface || iface_root(info->iface) != iterator_iface_ || info->iface->type_args.empty()) continue;
                Subst s;
                if (!unify(info->self, t, s, info->impl->type_params) || !bounds_hold(info->impl->type_params, s)) continue;
                mark_used(info->used);
                found.push_back(subst(info->iface->type_args[0], s));
            }
        }
        if (found.empty()) return nullptr;
        if (found.size() > 1) {
            error(at, name_of(t) + " is an iterator of " + name_of(found[0]) + " and of " + name_of(found[1]) +
                          ", so a loop can't tell which it goes over");
            return T.error;
        }
        return found[0];
    }

    // `for x in it` over an `Iterator`: `next` for each pass, on `it` when it's a place, or on a
    // variable with no name that holds it for the loop. Each value is the pass's own.
    Type* iterator_loop(Stmt* s, Type* t, Type* item, bool& by_mut, bool& par) {
        Expr* it = s->value;
        if (is_bad(item)) return T.error;
        if (by_mut) {
            error(it->span, "`for x in mut` changes the elements of a list, an array, a deque or a slot map, or a map's values, "
                            "where they are, and an iterator gives values, not places");
            by_mut = false;
        }
        if (par) {
            error(it->span, "a `parallel for` goes over a range or a list's elements, not an iterator, whose `next` gives "
                            "one value at a time");
            par = false;
        }
        Expr* recv = it;
        Local* held = nullptr;
        if (!place_root(it)) {
            // A name no program can write, so nothing else finds it, and none once it's checked,
            // so the C names it as the ownership pass's own values.
            held = ctx_.arena.make<Local>();
            held->name = ctx_.names.intern("the loop's iterator " + std::to_string(++held_iterators_));
            held->type = t;
            held->span = it->span;
            held->is_var = true;
            held->used = true;
            held->mutated = true;
            s->hidden = held;
            declare(held);
            recv = ctx_.arena.make<Expr>();
            recv->kind = ExprKind::name;
            recv->span = it->span;
            std::vector<Name> one{held->name};
            recv->path.parts = ctx_.arena.copy(one);
        }
        auto* callee = ctx_.arena.make<Expr>();
        callee->kind = ExprKind::field;
        callee->span = it->span;
        callee->lhs = recv;
        callee->member = n_next_;
        auto* call = ctx_.arena.make<Expr>();
        call->kind = ExprKind::call;
        call->span = it->span;
        call->callee = callee;
        s->iter_next = call;
        Type* r = check(call, nullptr);
        if (held) held->name = Name{};
        if (is_bad(r) || r->kind != TypeKind::optional) return T.error;
        return r->elem;
    }

    // Whether a pattern over an iterator's values names every part that owns memory, so nothing
    // the pass owns is left without a name to drop it by.
    bool names_owned_parts(const Pattern* p, const Type* t) {
        if (!p || is_bad(t) || is_copy(t) || p->kind == PatternKind::binding) return true;
        if (p->kind == PatternKind::tuple && t->kind == TypeKind::tuple && p->elems.size() == t->elems.size()) {
            for (std::size_t i = 0; i < p->elems.size(); i++) {
                if (!names_owned_parts(p->elems[i], t->elems[i])) return false;
            }
            return true;
        }
        return false;
    }

    // The name of the loop adaptor `e` calls, `x.enumerate()`, `x.rev()`, `x.zip(y)` or
    // `x.step_by(n)`, or empty (CLX-101).
    std::string adaptor_name(const Expr* e) const {
        if (e->kind != ExprKind::call || e->callee->kind != ExprKind::field || e->callee->parens || e->callee->is_tuple_index) {
            return "";
        }
        std::string m(text(e->callee->member));
        return m == "enumerate" || m == "rev" || m == "zip" || m == "step_by" ? m : "";
    }

    // `for x in xs.rev().enumerate()`: takes the adaptors off what the loop goes over, outermost
    // first, so it goes over `xs` in one loop, with them in `s`. They go in this order from the
    // outside: `enumerate`, `rev`, `enumerate` again when there wasn't one, then `zip` or `step_by`.
    void peel_adaptors(Stmt* s) {
        int stage = 0;  // 1 past an outer `enumerate`, 2 past `rev`, 3 past an inner `enumerate`, 4 past `zip` or `step_by`
        for (;;) {
            Expr* v = s->value;
            std::string m = adaptor_name(v);
            if (m.empty()) return;
            bool one = m == "zip" || m == "step_by";
            if (v->args.size() != (one ? 1u : 0u)) {
                error(v->span, q(m) + (m == "zip"       ? " takes one argument, the list or array to go over beside this one"
                                       : m == "step_by" ? " takes one argument, the step, as in `(0..n).step_by(2)`"
                                                        : " takes no arguments"));
                check_args(v);
            } else if (v->parts->trailing) {
                error(v->parts->trailing->span, q(m) + " doesn't take a closure");
            } else if (m == "enumerate") {
                if (s->enumerate) {
                    error(v->callee->span, "the loop already counts with `enumerate`");
                } else if (stage == 0 || stage == 2) {
                    s->enumerate = stage == 0 ? 1 : 2;
                } else {
                    error(v->callee->span, "`enumerate` goes outside `zip` and `step_by`, as in `xs.zip(ys).enumerate()`");
                }
                stage = stage == 0 ? 1 : 3;
            } else if (m == "rev") {
                if (s->rev) {
                    error(v->callee->span, "the loop already goes backwards with `rev`");
                } else if (stage <= 1) {
                    s->rev = true;
                } else {
                    error(v->callee->span, "`rev` goes outside `zip` and `step_by`, as in `(0..n).step_by(2).rev()`");
                }
                stage = 2;
            } else if (stage == 4) {
                error(v->callee->span, "`zip` and `step_by` go on what the loop goes over, once");
            } else {
                (m == "zip" ? s->zip_with : s->step) = v->args[0].value;
                stage = 4;
            }
            s->value = v->callee->lhs;
        }
    }

    // What each pass of a loop with adaptors gives, from `elem`, what the loop goes over gives,
    // after checking that it can have them. A zip's other list is borrowed for the loop too, by
    // way of `zip_root`.
    Type* adapt_loop(Stmt* s, Type* elem, bool& by_mut, bool& par, Local*& zip_root) {
        Expr* it = s->value;
        Type* t = it->type ? it->type : T.error;
        bool range = it->kind == ExprKind::range;
        bool plain = !range && !s->range_of && s->text_iter == BMethod::none;
        bool indexable = plain && (t->kind == TypeKind::list || t->kind == TypeKind::array) && !t->boxed;
        std::string what = range ? std::string("a range")
                           : s->range_of ? std::string("a part of a sorted table")
                           : s->text_iter != BMethod::none ? "the text's " + text_iter_name(s->text_iter)
                                                          : a_type(t);
        if (par) {
            error(it->span, "a `parallel for` goes over a range or a list's elements as they are, without `enumerate`, `rev`, "
                            "`zip` or `step_by`");
            par = false;
        }
        if (by_mut && (s->enumerate || s->zip_with || s->step)) {
            error(it->span, std::string("`for x in mut` changes each element where it is, so it can't ") +
                                (s->enumerate ? "count with `enumerate`" : s->zip_with ? "go beside another list with `zip`" : "step") +
                                "; go over the indexes and change " + q("xs[i]") + ", as in " + q("for i in 0..xs.len()"));
            by_mut = false;
        }
        if (s->step) {
            if (!range) {
                if (!is_bad(t)) error(s->step->span, "`step_by` goes over a range, as in `(0..n).step_by(2)`, not " + what);
                check(s->step, nullptr);
            } else {
                check(s->step, is_bad(elem) ? nullptr : elem);
            }
        }
        if (s->zip_with) {
            Type* zt = check(s->zip_with, nullptr);
            bool ok = !is_bad(t) && !is_bad(zt) && !is_bad(elem);
            if (!is_bad(t) && !indexable) {
                error(it->span, "`zip` goes over two lists or arrays side by side, not " + what);
                ok = false;
            } else if (!is_bad(zt) && ((zt->kind != TypeKind::list && zt->kind != TypeKind::array) || zt->boxed)) {
                error(s->zip_with->span, "`zip` goes over two lists or arrays side by side, not " + a_type(zt));
                ok = false;
            } else if (ok && !(zip_root = place_root(s->zip_with)) && !is_copy(zt)) {
                error(s->zip_with->span, "`zip` goes over a list in a variable, or in a part of one, which the loop reads in "
                                         "place; put this one in a `let` first");
                ok = false;
            }
            elem = ok ? T.tuple_of({elem, zt->elem}) : T.error;
        }
        if (s->rev && !range && !indexable && !is_bad(t)) {
            error(it->span, "`rev` goes backwards over a range, a list, an array or a zip of them, not " + what);
        }
        if (s->enumerate) {
            s->item_type = elem;
            elem = is_bad(elem) ? T.error : T.tuple_of({T.usize, elem});
        }
        return elem;
    }

    // What a loop over text goes over, for messages.
    static std::string text_iter_name(BMethod b) {
        switch (b) {
            case BMethod::runes: return "runes";
            case BMethod::chars: return "UTF-16 units";
            case BMethod::split: return "parts";
            case BMethod::lines: return "lines";
            case BMethod::to_bytes: return "bytes";
            default: return "words";
        }
    }

    // `for x in mut xs`: whether it can go over `xs` changing its elements, with `root` the variable
    // `xs` is in, if it's a place.
    bool mut_loop_over(Stmt* s, Local* root) {
        Expr* it = s->value;
        Type* t = it->type;
        if (s->range_of || s->text_iter != BMethod::none) {
            error(it->span, std::string("`for x in mut` changes the elements of a list, an array, a deque or a slot map, or a map's "
                                        "values, not ") +
                                (s->range_of ? std::string("a part of a sorted table") : "a text's " + text_iter_name(s->text_iter)));
            return false;
        }
        if (t->kind == TypeKind::set) {
            error(it->span, "a set's elements can't be changed where they are, since a change could move one; remove it "
                            "and insert the new value");
            return false;
        }
        if (t->kind == TypeKind::map && !s->map_values) {
            error(it->span, "a map's keys can't be changed where they are, since a change could move one; change its values with " +
                                q("for v in mut " + place_text(it) + ".values()"));
            return false;
        }
        if (!root) {
            error(it->span, "`for x in mut` changes the elements where they are, so it goes over a variable or a part of "
                            "one, not a value made here");
            return false;
        }
        require_writable(it, root, false);
        return true;
    }

    void push_loop(bool is_loop, bool stmt, Type* expected) {
        loops_.push_back(LoopCtx{next_loop_++, is_loop, stmt, expected, nullptr, false});
    }

    void check_condition(Expr* cond) {
        check(cond, T.bool_);
        if (cond->kind == ExprKind::bool_lit && cond->bool_value == false) {
            error(cond->span, "this condition is always false");
        }
    }

    // --- what could be written at an editor's cursor ---------------------------------------

    // Whether `n` is the marker the language server puts at the cursor. An instance of a generic
    // function has a copy of it, and the definition has answered already.
    bool at_cursor(Name n) const {
        const Completion* c = S_.check_opt.completion;
        return c && n == c->marker && !instance_mode_;
    }

    bool cursor_in_callee(const Expr* callee) const {
        if (callee->kind == ExprKind::name && callee->path.parts.size() == 1) {
            if (at_cursor(callee->path.parts[0])) return true;
            auto qn = qualified_.find(callee->path.parts[0]);
            return qn != qualified_.end() && at_cursor(qn->second.member);
        }
        return (callee->kind == ExprKind::field || callee->kind == ExprKind::optional_field) && at_cursor(callee->member);
    }

    // Whether `n` is the marker after a module's name, `fs.x`: gives what the module has.
    bool complete_module_item(Name n) {
        Completion* c = S_.check_opt.completion;
        if (!c || instance_mode_) return false;
        auto qn = qualified_.find(n);
        if (qn == qualified_.end() || qn->second.member != c->marker) return false;
        auto a = scope_->modules.find(qn->second.alias);
        if (a == scope_->modules.end()) return false;
        c->place = Completion::Place::name;
        for (const auto& [name, it] : scopes_.at(a->second.module)->items) {
            if (it->is_pub) c->found.push_back(item_candidate(name, it));
        }
        return true;
    }

    Candidate item_candidate(Name n, const Item* it) const {
        using Kind = Candidate::Kind;
        Kind k = it->kind == ItemKind::struct_      ? Kind::struct_
                 : it->kind == ItemKind::enum_      ? Kind::enum_
                 : it->kind == ItemKind::interface  ? Kind::interface
                 : it->kind == ItemKind::const_     ? Kind::constant
                 : it->kind == ItemKind::type_alias ? Kind::alias
                                                    : Kind::function;
        return Candidate{k, std::string(text(n)), {}, it, it->doc};
    }

    // Everything a name alone can mean here: with `types`, only what a type can start with.
    void complete_name(bool types) {
        Completion& c = *S_.check_opt.completion;
        c.place = types ? Completion::Place::type : Completion::Place::value;
        using Kind = Candidate::Kind;
        auto written = [](std::string_view n) { return !n.empty() && (std::isalpha(static_cast<unsigned char>(n[0])) || n[0] == '_'); };
        for (std::size_t i = types ? 0 : visible_.size(); i-- > 0;) {
            const Local* l = visible_[i];
            if (!written(text(l->name)) || at_cursor(l->name)) continue;
            c.found.push_back({l->is_param ? Kind::parameter : Kind::local, std::string(text(l->name)),
                               l->type ? std::string(l->type->name) : std::string(), nullptr, {}});
        }
        for (const Given& g : env_) c.found.push_back({Kind::type_parameter, std::string(text(g.first)), {}, nullptr, {}});
        for (const auto& [n, it] : scope_->items) c.found.push_back(item_candidate(n, it));
        for (const auto& [n, imp] : scope_->imports) {
            // `fs.read` is there too, once it's written somewhere.
            if (!imp.generated && !qualified_.count(n)) c.found.push_back(item_candidate(n, imp.item));
        }
        for (const auto& [n, imp] : scope_->modules) {
            if (!imp.generated) c.found.push_back({Kind::module, std::string(text(n)), module_name(imp.module), nullptr, imp.module->doc});
        }
        // `Error`, `Hasher` and `Ordering`, unless the module has its own.
        if (!core_scope_) return;
        for (const auto& [n, it] : core_scope_->items) {
            if (it->kind != ItemKind::fn && find_item(n) == it) c.found.push_back(item_candidate(n, it));
        }
    }

    // Where only an interface can go, `T: x` or `impl x for T`.
    void complete_interface() {
        Completion& c = *S_.check_opt.completion;
        c.place = Completion::Place::bound;
        auto add = [&](Name n, const Item* it) {
            if (it && it->kind == ItemKind::interface) c.found.push_back(item_candidate(n, it));
        };
        for (const auto& [n, it] : scope_->items) add(n, it);
        for (const auto& [n, imp] : scope_->imports) {
            if (!imp.generated && !qualified_.count(n)) add(n, imp.item);
        }
        if (!core_scope_) return;
        for (const auto& [n, it] : core_scope_->items) {
            if (find_item(n) == it) add(n, it);
        }
    }

    // `Display` and the other interfaces the language itself calls have functions no code names.
    bool callable_by_name(const Item* iface) const { return prop_of(iface) < 0 && operator_of(iface) < 0 && !indexing(iface); }

    // What `v.x` can be on a value of type `t`, or `T.x` on the type itself: its fields, variants
    // and what its impls have. The methods built into the compiler aren't here.
    void complete_member(Type* t, bool on_type) {
        Completion& c = *S_.check_opt.completion;
        c.place = on_type ? Completion::Place::name : Completion::Place::member;
        (on_type ? c.named : c.on) = t;
        using Kind = Candidate::Kind;
        std::unordered_set<Name> seen;
        auto add = [&](Item* m, const Subst& s, bool shown) {
            if (!shown || (m->kind != ItemKind::fn && m->kind != ItemKind::const_)) return;
            if (m->kind == ItemKind::fn ? m->is_method == on_type : !on_type) return;
            if (!seen.insert(m->name).second) return;
            bool fn = m->kind == ItemKind::fn;
            std::string detail = fn && m->result_type ? signature_text(m, s) : std::string();
            c.found.push_back({!fn ? Kind::constant : on_type ? Kind::function : Kind::method, std::string(text(m->name)),
                               std::move(detail), m, m->doc});
        };
        if (t->kind == TypeKind::struct_ && !on_type) {
            ensure_filled(t);
            for (const FieldDecl& f : t->item->fields) {
                if (!field_visible(t->item, f)) continue;
                c.found.push_back({Kind::field, std::string(text(f.name)), f.resolved ? std::string(f.resolved->name) : std::string(),
                                   nullptr, f.doc});
            }
        }
        if (t->kind == TypeKind::tuple && !on_type) {
            for (std::size_t i = 0; i < t->elems.size(); i++) {
                c.found.push_back({Kind::field, std::to_string(i), std::string(t->elems[i]->name), nullptr, {}});
            }
        }
        if (t->boxed && !on_type) c.found.push_back({Kind::field, "value", std::string(t->elem->name), nullptr, {}});
        if (t->kind == TypeKind::enum_ && on_type) complete_variants(t);
        if (t->kind == TypeKind::param) {
            for (Item* b : t->bounds) {
                if (!callable_by_name(b)) continue;
                for (Item* m : b->members) add(m, iface_subst(b, t), true);
            }
            return;
        }
        // Its own functions come before its interfaces', as a call finds them.
        auto found = impls_by_head_.find(head(t));
        if (found == impls_by_head_.end()) return;
        for (bool own : {true, false}) {
            for (ImplInfo* info : found->second) {
                if (own != !info->iface) continue;
                if (info->iface && (!visible(iface_root(info->iface)) || !callable_by_name(info->iface))) continue;
                Subst s;
                if (!is_identity(t) && !(info->impl->type_params.empty() && info->self == t) &&
                    (!unify(info->self, t, s, info->impl->type_params) || !bounds_hold(info->impl->type_params, s))) {
                    continue;
                }
                for (Item* m : info->impl->members) add(m, s, info->iface || visible(m));
                if (!info->iface) continue;
                for (Item* m : info->iface->members) {
                    if (m->kind == ItemKind::fn && m->body) add(m, iface_subst(subst_iface(info->iface, s), t), true);
                }
            }
        }
    }

    // The variants of the enum `t`, as `Circle`, or as `Shape.Circle` where a pattern goes.
    void complete_variants(Type* t) {
        Completion& c = *S_.check_opt.completion;
        for (const VariantDecl& v : t->item->variants) {
            std::string data;
            for (Type* x : v.types) data += (data.empty() ? "" : ", ") + std::string(x->name);
            c.found.push_back({Candidate::Kind::variant, std::string(text(v.name)), data.empty() ? data : "(" + data + ")", t->item, v.doc});
        }
    }

    // What a pattern for a value of type `t` can start with.
    void complete_pattern(Type* t) {
        Completion& c = *S_.check_opt.completion;
        c.place = Completion::Place::name;
        if (t->kind == TypeKind::enum_) complete_variants(t);
        // A call that can fail gives an enum no one wrote, of `ok` and `err`.
        if ((t->kind == TypeKind::enum_ || t->kind == TypeKind::struct_) && t->item && !t->is_result) {
            const Item* it = t->generic ? t->generic : t->item;
            c.found.push_back(item_candidate(it->name, it));
        }
        if (t->kind == TypeKind::optional) {
            c.found.push_back({Candidate::Kind::variant, "some", "(" + std::string(t->elem->name) + ")", nullptr, {}});
            c.found.push_back({Candidate::Kind::variant, "none", {}, nullptr, {}});
        }
    }

    // The fields of a struct literal that it doesn't give yet.
    void complete_literal(const Expr* e, Type* t) {
        Completion& c = *S_.check_opt.completion;
        c.place = Completion::Place::name;
        for (const FieldDecl& f : t->item->fields) {
            bool given = !field_visible(t->item, f);
            for (const FieldInit& i : e->parts->fields) given = given || i.name == f.name;
            if (given) continue;
            c.found.push_back({Candidate::Kind::field, std::string(text(f.name)),
                               f.resolved ? std::string(f.resolved->name) : std::string(), nullptr, f.doc});
        }
    }

    // --- expressions -----------------------------------------------------------------------

    // Checks `e`, which should have type `expected` if that isn't null, and returns its type.
    Type* check(Expr* e, Type* expected) {
        const TypeExpr* written = written_for_ == e ? written_ : nullptr;
        written_for_ = nullptr;
        written_ = nullptr;
        bool part = e == place_lhs_;  // a part of a place, checked when the whole place is
        Type* t = infer(e, expected);
        if (mut_loops_ && !part && !is_bad(t)) check_exclusive(e);
        if (t->has_pointer) t = pointer_value(e, t);
        if (t->scoped && !t->arena_list) {
            error(e->span, name_of(t) + " holds an `ArenaList`, which can't be inside another type, since its memory goes "
                                        "when its arena is reset");
            t = T.error;
        }
        if (t->is_result && e != result_ok_) t = result_value(e);
        e->type = t;
        if (e->parts->to_dyn) e->add(ctx_.arena).to_dyn = nullptr;
        // CLX-72: a value whose type implements `I`, where a `dyn I` is wanted, becomes one.
        if (expected && expected->kind == TypeKind::dyn && !is_bad(t) && t != expected && to_dyn(e, t, expected)) {
            return expected;
        }
        // CLX-141: a `str` argument for a `String` parameter that's only looked at is a `String`
        // viewing the same bytes. It keeps its type, so it's worked out as the `str` it is.
        if (e == str_view_ok_ && t == T.str && expected == T.string) {
            e->str_view = true;
            return T.string;
        }
        // A `*T` goes where a `*const T` is wanted, as C's `T*` does where a `T const*` is: a
        // pointer that can write can be one that only reads (CLX-332).
        if (expected && expected->kind == TypeKind::pointer && expected->is_const && t->kind == TypeKind::pointer &&
            !t->is_const && t->elem == expected->elem) {
            e->type = expected;
            return expected;
        }
        if (expected && !is_bad(expected) && !is_bad(t) && t != expected && t->kind != TypeKind::never) {
            mismatch(e, expected, t, written);
            return T.error;
        }
        return t;
    }

    // The next `check` is of `e`, against the type `w` writes, as its declaration has it (CLX-436).
    void expect_written(Expr* e, const TypeExpr* w) {
        written_for_ = e;
        written_ = w;
    }

    // `want` in a message, and as `w` wrote it when that names an alias: "`Pt`, which is `(f64, f64)`".
    std::string spelled(const Type* want, const TypeExpr* w) {
        if (!w || !w->via_alias || w->written != want) return name_of(want);
        return q(span_source(w->span)) + ", which is " + name_of(want);
    }

    // What tells apart two types that are written the same, or nothing if they aren't: which modules
    // the structs or enums that differ in them come from.
    std::string namesakes(const Type* a, const Type* b) const {
        if (a->name != b->name) return "";
        for (;;) {
            if (!a || !b || a == b || a->kind != b->kind) return "";
            if (a->kind == TypeKind::struct_ || a->kind == TypeKind::enum_) {
                const Item *x = a->generic ? a->generic : a->item, *y = b->generic ? b->generic : b->item;
                if (x != y) {
                    if (!x->module || !y->module || x->module == y->module) return "";
                    return "; there are two called " + q(text(x->name)) + ", and this is " + q(module_name(y->module)) + "'s, not " +
                           q(module_name(x->module)) + "'s";
                }
            }
            const Type *next = nullptr, *other = nullptr;
            auto differ = [&](const Type* m, const Type* n) {
                if (!next && m && n && m != n) next = m, other = n;
            };
            differ(a->key, b->key);
            differ(a->elem, b->elem);
            for (std::size_t i = 0; i < a->elems.size() && i < b->elems.size(); i++) differ(a->elems[i], b->elems[i]);
            for (std::size_t i = 0; i < a->args.size() && i < b->args.size(); i++) differ(a->args[i], b->args[i]);
            a = next;
            b = other;
        }
    }

    // `e`, where it may be a `T ! E`: the operand of `try` or `!`, or what `match`, `if let` or
    // `let ... else` matches.
    Type* handled(Expr* e, Type* expected = nullptr) {
        Expr* saved = result_ok_;
        result_ok_ = e;
        Type* t = check(e, expected);
        result_ok_ = saved;
        return t;
    }

    // D91: a result is handled where the call is, so an error is never stored, passed on or
    // dropped without the code saying what happens to it.
    Type* result_value(Expr* e) {
        // `f().context(...)` is `f`'s result, with its error made an `Error`.
        const Expr* named = e->kind == ExprKind::call && e->call == CallKind::context ? e->callee->lhs : e;
        std::string what = named->kind == ExprKind::call && named->call != CallKind::context && named->item
                               ? q(text(named->item->name))
                               : std::string("this call");
        error(e->span, what + " can fail, so handle its error here: pass it up with `try`, match `ok` and `err` with "
                              "`match`, or unwrap it with `!`");
        return T.error;
    }

    // `try f()`: the call's value, or its error returned from this function. What's expected of it
    // is expected of the call's value, so a generic call can learn its types from it.
    Type* check_try(Expr* e, Type* expected) {
        if (!closures_.empty()) {
            error(e->span, "a closure can't fail yet, so it can't pass an error up with `try`; handle it in its body, "
                           "with `match` or `!`");
            check(e->lhs, nullptr);
            return T.error;
        }
        Expr* was_call = try_call_;
        Type* was_expected = try_expected_;
        try_call_ = e->lhs;
        try_expected_ = expected;
        Type* t = handled(e->lhs);
        try_call_ = was_call;
        try_expected_ = was_expected;
        if (is_bad(t)) return T.error;
        if (!t->is_result) {
            error(e->span, "`try` passes up the error of a call that can fail, but this is " + a_type(t) + ", which can't fail");
            return T.error;
        }
        if (!par_.empty()) {
            error(e->span, "a `parallel for` runs every iteration, so its body can't pass an error up with `try`; "
                           "handle it with `match`");
            return ok_type(t);
        }
        if (!fn_) {
            error(e->span, "`try` passes an error up, so it can only be used in a function");
            return ok_type(t);
        }
        Type* rt = fn_->result_type;
        if (is_bad(rt)) return ok_type(t);
        if (!rt->is_result) {
            error(e->span, "`try` passes the error up, but " + q(text(fn_->name)) + " can't fail; handle the error with " +
                               "`match`, or declare `! " + std::string(err_type(t)->name) + "` on " + q(text(fn_->name)));
            return ok_type(t);
        }
        // An instance's copy of the expression starts again, since its types may need no conversion.
        e->item = nullptr;
        Type* from = err_type(t);
        Type* to = err_type(rt);
        if (from != to && !is_bad(from) && !is_bad(to)) {
            e->item = error_conversion(from, to, e->span);
            // Any error that can be shown becomes an `Error` without a `From` (CLX-95).
            if (!e->item && to == error_type()) {
                e->item = to_error(from, e->span);
                return ok_type(t);
            }
            if (!e->item && from == error_type()) {
                error(e->span, "`try` passes the error up, but this call fails with an `Error`, which holds only an error's text, "
                               "and " + q(text(fn_->name)) + " fails with " + a_type(to) + "; declare `! Error` on " +
                               q(text(fn_->name)) + " too");
                return ok_type(t);
            }
            if (!e->item) {
                error(e->span, "`try` passes the error up, but this call fails with " + a_type(from) + " and " +
                                   q(text(fn_->name)) + " fails with " + a_type(to) + "; to convert one to the other, implement " +
                                   q("From<" + std::string(from->name) + ">") + " for " + name_of(to));
            }
        }
        return ok_type(t);
    }

    // D23: a pointer is only ever a value of its own, used inside `unsafe`.
    Type* pointer_value(Expr* e, Type* t) {
        if (t->kind != TypeKind::pointer) {
            error(e->span, name_of(t) + " holds a pointer, which can't be inside another type yet");
            return T.error;
        }
        if (unsafe_depth_ == 0) {
            error(e->span, "this is a pointer, " + name_of(t) + ", which can only be used inside `unsafe`");
            return T.error;
        }
        unsafe_used_ = true;
        return t;
    }

    // `unsafe { }`: a block where pointers and C functions can be used. One that uses neither, or
    // that's already inside another, is an error, so every `unsafe` marks something unsafe.
    Type* check_unsafe(Expr* e, Type* expected, bool stmt) {
        for (ClosureCtx& c : closures_) c.item->uses_unsafe = true;
        Span kw{e->span.file, e->span.begin, e->span.begin + 6};
        BlockUse use = stmt ? BlockUse::stmt : BlockUse::value;
        if (!note_unsafe_use(kw, "`unsafe`")) {
            safe_only_suppress_++;
            unsafe_depth_++;
            Type* t = check_block(e->block, expected, use);
            unsafe_depth_--;
            safe_only_suppress_--;
            return t;
        }
        if (std::uint8_t iso = in_isolate()) {
            if (iso == 4) {
                error(kw, "a plugin's call can't use `unsafe`, whose pointers could keep memory its heap frees, or change "
                          "what's outside it and leave it half changed if the call panics");
            } else {
                error(kw, "a closure given to `isolate` can't use `unsafe`, whose pointers could change what's outside it "
                          "and leave it half changed if the closure panics; call `isolate_unsafe`, in `unsafe`, for code "
                          "that leaves what it changes whole wherever it could panic");
            }
            unsafe_depth_++;
            Type* t = check_block(e->block, expected, use);
            unsafe_depth_--;
            return t;
        }
        if (unsafe_depth_ > 0) {
            error(kw, "this is already inside `unsafe`; remove the inner `unsafe`");
            return check_block(e->block, expected, use);
        }
        std::size_t before = ctx_.diags.error_count();
        unsafe_used_ = false;
        unsafe_depth_++;
        // A block that only wraps a call that can fail, as in `match unsafe { Library.open(p) }`,
        // has its result handled where the call is (D91).
        Expr* saved = result_ok_;
        if (result_ok_ == e && e->block->stmts.empty() && e->block->tail) result_ok_ = e->block->tail;
        Type* t = check_block(e->block, expected, use);
        result_ok_ = saved;
        unsafe_depth_--;
        if (!unsafe_used_ && ctx_.diags.error_count() == before) {
            error(kw, "nothing in this block needs `unsafe`; remove it");
        }
        unsafe_used_ = false;
        return t;
    }

    void mismatch(Expr* e, Type* want, Type* got, const TypeExpr* written = nullptr) {
        // CLX-289: `for i in 0..3` counts in `i32`, its literals' type, so each use as an index
        // was an error of its own that offered `usize.wrap(...)`. The range is what to change:
        // it's said once, there, and the variable's other uses are left alone.
        if (e->kind == ExprKind::name && e->local && e->local->literal_range && got == T.i32 && is_integral(want)) {
            Local* l = e->local;
            if (l->range_hinted) return;
            l->range_hinted = true;
            Expr* r = l->literal_range;
            const bool index = indexed_ && indexed_->rhs == e;
            const Expr* base = index ? indexed_->lhs : nullptr;
            std::string w(want->name);
            auto digits = [](const Expr* x) {
                if (x->kind == ExprKind::int_lit) return std::string(x->literal->digits);
                if (x->kind == ExprKind::unary && x->lhs->kind == ExprKind::int_lit) return "-" + std::string(x->lhs->literal->digits);
                return std::string("...");
            };
            std::string lo = digits(r->lhs), hi = digits(r->rhs);
            std::string msg = q(std::string(text(l->name))) + " counts over a range of literals, which is " + a_type(got) +
                              ", but it's used as " + (index ? "an index, " + a_type(want) : a_type(want)) + "; write ";
            std::string typed = q(lo + w + (r->inclusive ? "..=" : "..") + hi);
            if (want == T.usize && base && base->kind == ExprKind::name && !r->inclusive && lo == "0") {
                msg += q("0.." + std::string(text(base->path.parts[0])) + ".len()") + " to go over its indexes, or " + typed;
            } else {
                msg += typed;
            }
            error(r->span, msg);
            return;
        }
        std::string msg = "expected " + spelled(want, written) + ", found " + name_of(got) + namesakes(want, got);
        if (is_numeric(want) && (is_numeric(got) || is_integral(got))) {
            if (exact_conversion(got, want)) {
                msg += "; convert it with " + q(std::string(want->name) + "(...)");
            } else {
                msg += "; " + lossy_hint(got, want);
            }
        } else if (is_integral(want) && is_integral(got)) {
            msg += "; " + (exact_conversion(got, want) ? "convert it with " + q(std::string(want->name) + "(...)")
                                                        : lossy_hint(got, want));
        } else if (want == T.string && got == T.str) {
            msg += "; make one with " + q("String(...)");
        } else if (want == T.str && got == T.string) {
            msg += "; take a `String` here instead";
        } else if (want->kind == TypeKind::optional && want->elem == got) {
            msg += "; a value doesn't become an optional by itself: write " + q("some(...)");
        } else if (got->kind == TypeKind::optional && got->elem == want) {
            msg += is_some_call(e) ? std::string("; `some(...)` makes an optional, so remove it")
                                   : std::string("; unwrap it with `??`, `!`, `if let` or `let ... else`");
        } else if (want->kind == TypeKind::dyn && got->kind != TypeKind::dyn) {
            const Type* h = handle_inside(got);
            msg += got->scoped || got->kind == TypeKind::closure
                       ? "; " + a_type(got) + " can't be kept in a `dyn`"
                   : h ? "; a `dyn` can be copied, and " + name_of(got) + (h == got ? " can't" : " holds " + name_of(h) + ", which can't")
                       : ", which doesn't implement " + q(iface_text(want->item));
        }
        error(e->span, msg);
    }

    std::string lossy_hint(const Type* from, const Type* to) {
        std::string t(to->name);
        if (is_float(from) && is_int(to)) {
            if (to == T.i32 || to == T.i64) return "Java's cast is " + q(t + ".saturate(...)");
            return "convert to i32 first, as Java's cast does: " + q(t + ".wrap(i32.saturate(...))");
        }
        if (is_float(to)) return "round it with " + q(t + ".nearest(...)");
        if (is_integral(from) && is_integral(to)) {
            if (to->kind == TypeKind::rune) return "" + a_type(from) + " may not be a valid rune";
            return "keep the low bits with " + q(t + ".wrap(...)") + ", as Java's cast does";
        }
        return "there's no conversion between them";
    }

    bool is_untyped_literal(const Expr* e) const {
        if (e->kind == ExprKind::int_lit || e->kind == ExprKind::float_lit || e->kind == ExprKind::char_lit) {
            return e->literal->suffix.empty();
        }
        if (e->kind == ExprKind::unary && e->op == Op::neg) return is_untyped_literal(e->lhs);
        if (e->kind == ExprKind::none_lit) return true;
        if (is_some_call(e)) return is_untyped_literal(e->args[0].value);
        return false;
    }

    bool is_some_call(const Expr* e) const {
        return e->kind == ExprKind::call && e->callee->kind == ExprKind::name && e->args.size() == 1 &&
               text(e->callee->path.parts[0]) == "some" && !find_local(e->callee->path.parts[0]);
    }

    // Two operands that must have the same type. An untyped literal on the left takes its type
    // from the right, so `1 + x` works like `x + 1`.
    // The two sides of a comparison, which must be the same type, except that text compares with
    // text: a `String` with a `str`, as views of their bytes (CLX-141).
    Type* compare_pair(Expr* a, Expr* b) {
        if (is_untyped_literal(a)) return check_pair(a, b, nullptr);
        Type* ta = check(a, nullptr);
        if (is_bad(ta)) {
            check(b, nullptr);
            return T.error;
        }
        bool text = ta->kind == TypeKind::str || ta->kind == TypeKind::string;
        if (!text) {
            Type* tb = check(b, ta->kind == TypeKind::never ? nullptr : ta);
            if (ta->kind == TypeKind::never) return tb;
            return is_bad(tb) ? tb : ta;
        }
        Type* tb = check(b, nullptr);
        if (is_bad(tb)) return tb;
        if (tb->kind != TypeKind::str && tb->kind != TypeKind::string && tb->kind != TypeKind::never) {
            mismatch(b, ta, tb);
            return T.error;
        }
        return ta;
    }

    Type* check_pair(Expr* a, Expr* b, Type* want) {
        if (is_untyped_literal(a) && !is_untyped_literal(b)) {
            Type* tb = check(b, want);
            Type* ta = check(a, is_bad(tb) ? want : tb);
            return is_bad(ta) ? ta : tb;
        }
        Type* ta = check(a, want);
        if (is_bad(ta)) {
            check(b, nullptr);
            return T.error;
        }
        Type* tb = check(b, ta->kind == TypeKind::never ? nullptr : ta);
        if (ta->kind == TypeKind::never) return tb;
        return is_bad(tb) ? tb : ta;
    }

    Type* infer(Expr* e, Type* expected) {
        switch (e->kind) {
            case ExprKind::int_lit: return int_literal(e, expected, false);
            case ExprKind::float_lit: return float_literal(e, expected, false);
            case ExprKind::char_lit: return char_literal(e, expected);
            case ExprKind::bool_lit:
                e->is_const = e->has_bits = true;
                e->const_bits = e->bool_value;
                return T.bool_;
            case ExprKind::string_lit: return string_literal(e, expected, false);
            case ExprKind::none_lit:
                e->is_const = true;
                if (expected && expected->kind == TypeKind::optional) return expected;
                if (expected && !is_bad(expected)) {
                    error(e->span, "expected " + name_of(expected) + ", found `none`, which is an optional");
                } else if (!expected && !(find_test_ && find_test_->reported && find_test_->none == e)) {
                    error(e->span, "can't tell what kind of optional `none` is; give it a type, such as "
                                   "`let x: i32? = none`");
                }
                return T.error;
            case ExprKind::name:
            case ExprKind::self: return name_value(e, expected);
            case ExprKind::unary: return unary(e, expected);
            case ExprKind::binary: return binary(e, expected);
            case ExprKind::range:
                error(e->span, "a range can only be used in a `for` loop for now");
                return T.error;
            case ExprKind::call: return call(e, expected);
            case ExprKind::field: return field(e, expected);
            case ExprKind::index: {
                place_lhs_ = e->lhs;
                Type* base = check(e->lhs, nullptr);
                // `a[k]` on a struct, an enum or a type parameter calls `Index` (CLX-72).
                if (operator_type(base) && !e->box_value) return index_call(e, base, expected);
                return index_type(e, base);
            }
            case ExprKind::slice: return slice_type(e);
            case ExprKind::struct_lit: return struct_literal(e, expected);
            case ExprKind::array_lit: return array_literal(e, expected);
            case ExprKind::tuple: return tuple_literal(e, expected);
            case ExprKind::block: return check_block(e->block, expected, BlockUse::value);
            case ExprKind::if_: return check_if(e, expected, false);
            case ExprKind::loop: return check_loop(e, expected, false);
            case ExprKind::match: return check_match(e, expected, false);
            case ExprKind::closure: return closure_value(e, expected);
            case ExprKind::optional_field: return optional_field(e);
            case ExprKind::unwrap: {
                Type* t = handled(e->lhs);
                if (is_bad(t)) return T.error;
                if (t->is_result) return ok_type(t);
                if (t->kind != TypeKind::optional) {
                    error(e->span, "`!` unwraps an optional or the result of a call that can fail, but this is " + a_type(t));
                    return T.error;
                }
                return t->elem;
            }
            case ExprKind::try_: return check_try(e, expected);
            case ExprKind::unsafe_block: return check_unsafe(e, expected, false);
        }
        return T.error;
    }

    // --- literals --------------------------------------------------------------------------

    Type* suffix_type(const Expr* e) {
        std::string_view sfx = e->literal->suffix;
        if (sfx.empty()) return nullptr;
        Type* t = T.primitive(sfx);
        if (!t || !(is_int(t) || is_float(t))) {
            error(e->span, "unknown literal suffix " + q(sfx));
            return T.error;
        }
        return t;
    }

    Type* int_literal(Expr* e, Type* expected, bool negative) {
        Type* t = suffix_type(e);
        if (t && is_bad(t)) return t;
        if (!t) {
            if (expected && is_int(expected)) {
                t = expected;
            } else if (expected && is_float(expected)) {
                error(e->span, "an integer literal isn't " + a_type(expected) + "; write " +
                                   q(std::string(e->literal->digits) + ".0"));
                return T.error;
            } else if (expected && (expected->kind == TypeKind::char_ || expected->kind == TypeKind::rune)) {
                error(e->span, "an integer literal isn't " + a_type(expected) + "; write a character literal such as `'a'`");
                return T.error;
            } else {
                t = T.i32;
            }
        }
        if (e->literal->overflow) {
            error(e->span, "this literal is too large for any integer type");
            return T.error;
        }
        std::uint64_t v = e->literal->int_value;
        IntRange r = t->is_usize ? IntRange{0, 0xFFFFFFFFu} : source_range(t);
        if (negative && !t->is_signed) {
            error(e->span, name_of(t) + " can't be negative");
            return T.error;
        }
        if (negative ? v > r.neg : v > r.pos) {
            std::string src = literal_source(e);
            std::string msg = std::string(negative ? "-" : "") + src + " doesn't fit in " + name_of(t);
            if (t->is_usize) msg += ", which is 32 bits on some targets; use u64 for larger values";
            else msg += " (" + range_text(t) + ")";
            error(e->span, msg);
            bool radix = src.size() > 2 && src[0] == '0' && (src[1] == 'x' || src[1] == 'b' || src[1] == 'o');
            if (radix && t->is_signed && e->literal->suffix.empty() && v <= (t->bits == 64 ? UINT64_MAX : (std::uint64_t{1} << t->bits) - 1)) {
                std::string u = "u" + std::to_string(t->bits);
                note(e->span, "for the bit pattern, as Java reads a hex literal, write " +
                                  q(std::string(t->name) + ".wrap(" + src + u + ")"));
            }
            return T.error;
        }
        e->is_const = e->has_bits = true;
        e->const_bits = negative ? 0 - v : v;
        return t;
    }

    std::string range_text(const Type* t) {
        IntRange r = source_range(t);
        if (!t->is_signed) return "0 to " + std::to_string(r.pos);
        return "-" + std::to_string(r.neg) + " to " + std::to_string(r.pos);
    }

    Type* float_literal(Expr* e, Type* expected, bool negative) {
        Type* t = suffix_type(e);
        if (t && is_bad(t)) return t;
        std::string_view digits = e->literal->digits;
        if (digits.find_first_of(".e") == std::string_view::npos) {
            error(e->span, "write a float literal with a fraction: " + q(std::string(digits) + ".0" + std::string(e->literal->suffix)));
            return T.error;
        }
        if (t && !is_float(t)) {
            error(e->span, "a float literal can't have the suffix " + q(e->literal->suffix));
            return T.error;
        }
        if (!t) {
            if (expected && is_float(expected)) {
                t = expected;
            } else if (expected && is_int(expected)) {
                error(e->span, "a float literal isn't " + a_type(expected));
                return T.error;
            } else {
                t = T.f64;
            }
        }
        std::string s(digits);
        double v;
        bool nonzero = s.find_first_of("123456789") < s.find('e');
        if (t == T.f32) {
            float f = std::strtof(s.c_str(), nullptr);
            if (std::isinf(f)) {
                error(e->span, "this literal is too large for f32");
                return T.error;
            }
            if (f == 0.0f && nonzero) {
                error(e->span, "this literal is too small for f32: it would be 0");
                return T.error;
            }
            v = f;
        } else {
            v = std::strtod(s.c_str(), nullptr);
            if (std::isinf(v)) {
                error(e->span, "this literal is too large for f64");
                return T.error;
            }
            if (v == 0.0 && nonzero) {
                error(e->span, "this literal is too small for f64: it would be 0");
                return T.error;
            }
        }
        if (negative) v = -v;
        e->is_const = e->has_bits = true;
        std::memcpy(&e->const_bits, &v, sizeof v);
        return t;
    }

    Type* char_literal(Expr* e, Type* expected) {
        Type* t = expected && expected->kind == TypeKind::char_ ? T.char_ : T.rune;
        if (expected && !is_bad(expected) && expected->kind != TypeKind::char_ && expected->kind != TypeKind::rune) {
            if (is_int(expected)) {
                error(e->span, "a character literal isn't " + a_type(expected) + "; convert it with " +
                                   q(std::string(expected->name) + "(...)"));
                return T.error;
            }
        }
        if (t == T.char_ && e->literal->int_value > 0xFFFF) {
            error(e->span, "this character doesn't fit in a char, which is one UTF-16 code unit; use a rune");
            return T.error;
        }
        e->is_const = e->has_bits = true;
        e->const_bits = e->literal->int_value;
        return t;
    }

    // A string literal is a `str`, or a `String` where one is expected, which costs nothing since
    // the `String` doesn't own the literal's bytes. One with `{...}` parts is a `String` built when
    // it runs, except as the message of `print` and the others, which print the parts (`printed`).
    Type* string_literal(Expr* e, Type* expected, bool printed) {
        if (e->literal->name) {
            not_yet(e->span, "string prefixes");
            return T.error;
        }
        // The parts are worked out in order. A part that's `Copy` is copied then, but one that owns
        // memory is shown as it is once they all are, so a later part can't change it.
        std::size_t held = loop_borrows_.size();
        std::size_t next = 0;
        for (const StringPart& sp : e->literal->parts) {
            if (!sp.is_expr || next >= e->parts->interpolations.size()) continue;
            Expr* part = e->parts->interpolations[next++];
            Type* t = check(part, nullptr);
            if (!is_bad(t) && !printable(t)) error(part->span, name_of(t) + " can't be shown in a string" + lacking(t, true));
            else check_format(sp.spec, t);
            Local* root = place_root(part);
            if (root && !is_bad(t) && !is_copy(t)) loop_borrows_.push_back({root, field_path(part), part, true});
        }
        loop_borrows_.resize(held);
        e->is_const = e->parts->interpolations.empty();
        if (printed) return T.str;
        if (!e->parts->interpolations.empty() || expected == T.string) return T.string;
        return T.str;
    }

    // Which parts of `{x:spec}` a value of type `t` takes. Integers take everything but a
    // precision; floats everything but `#` and the integer kinds; and anything else only a fill,
    // an alignment and a width, with a precision for text, the most runes to write.
    void check_format(const FormatSpec& f, Type* t) {
        if (!f.present || is_bad(t)) return;
        auto kind_text = [&] { return std::string("`") + f.kind + "`"; };
        if (is_int(t)) {
            bool bits = f.kind == 'x' || f.kind == 'X' || f.kind == 'o' || f.kind == 'b';
            if (f.precision >= 0) {
                error(f.span, "an integer has no digits after the point; `.N` is for floats, and for text the most runes to write");
            } else if (f.kind == 'e' || f.kind == 'E' || f.kind == '%') {
                error(f.span, kind_text() + " is for floats; convert the integer first, as in " + q(std::string("{f64(n):") + f.kind + "}"));
            } else if (bits && f.plus) {
                error(f.span, "`+` is for decimal numbers; hex, octal and binary write the bits, with no sign");
            } else if (bits && f.group == ',') {
                error(f.span, "`,` groups decimal digits; group hex, octal and binary digits with `_`");
            } else if (f.alt && !bits) {
                error(f.span, "`#` puts `0x`, `0o` or `0b` before hex, octal or binary digits, so it needs `x`, `X`, `o` or `b` too");
            }
            return;
        }
        if (is_float(t)) {
            if (f.kind == 'x' || f.kind == 'X' || f.kind == 'o' || f.kind == 'b') {
                error(f.span, "a float isn't written in hex, octal or binary; " + q("{x.to_bits():x}") + " writes its bits");
            } else if (f.alt) {
                error(f.span, "`#` is for integers in hex, octal or binary");
            } else if (f.group && (f.kind == 'e' || f.kind == 'E')) {
                error(f.span, "the digits of scientific notation aren't grouped");
            }
            return;
        }
        bool text = t->kind == TypeKind::str || t->kind == TypeKind::string;
        std::string flag = f.plus ? "+" : f.alt ? "#" : f.zero ? "0" : f.group ? std::string(1, f.group) : "";
        if (f.kind) {
            error(f.span, kind_text() + " is for numbers, not " + a_type(t));
        } else if (!flag.empty()) {
            error(f.span, "`" + flag + "` is for numbers, not " + a_type(t) + "; " + a_type(t) + " takes a fill, an alignment and a width");
        } else if (f.precision >= 0 && !text) {
            error(f.span, "`.N` is the most runes of text, or the digits after a float's point; " + a_type(t) +
                              " takes a fill, an alignment and a width");
        }
    }

    // The derived properties `Equal`, `Display` and `Hash`: whether `==` works on the type,
    // whether `{x}` in a string can show it, and whether it can be a map's key or in a set. A
    // struct, enum, tuple, array, optional or list has one when everything it holds does, and a
    // map or a set has `Equal` and `Display` the same way. So a generic parameter lacks one
    // without the bound, a pointer can't be shown, and neither a float nor a pointer has `Hash`:
    // `NaN` isn't equal to itself, and an address would make a table's order differ between runs
    // (D94). A map or a set has no `Hash` either. `JavaHash`, Java's `hashCode`, is built into the
    // integers, `bool`, `char`, `rune`, text and lists of them, as Java's boxes, `String` and
    // `List` have it; a struct or an enum only has one it writes, as a Java class does (D105).
    enum Prop { p_equal = 0, p_display = 1, p_hash = 2, p_order = 3, p_java_hash = 4 };
    bool equatable(const Type* t) { return derived(t, p_equal); }
    bool printable(const Type* t) { return derived(t, p_display); }
    bool hashable(const Type* t) { return derived(t, p_hash); }
    bool orderable(const Type* t) { return derived(t, p_order); }
    bool java_hashable(const Type* t) { return derived(t, p_java_hash); }

    bool derived(const Type* t, int prop) {
        switch (t->kind) {
            case TypeKind::bool_: case TypeKind::int_: case TypeKind::char_: case TypeKind::rune: case TypeKind::str:
            case TypeKind::string: return true;
            case TypeKind::float_: return prop == p_equal || prop == p_display;
            case TypeKind::simd: return prop == p_equal || prop == p_display;
            case TypeKind::pointer: return prop == p_equal;
            case TypeKind::param:
                switch (prop) {
                    case p_equal: return t->equal_bound || t->hash_bound || t->order_bound || t->java_hash_bound;
                    case p_display: return t->display_bound;
                    case p_hash: return t->hash_bound;
                    case p_java_hash: return t->java_hash_bound;
                    default: return t->order_bound;
                }
            case TypeKind::list:
                if (t->heap && (prop == p_hash || prop == p_order || prop == p_java_hash)) return false;
                if (t->boxed && prop == p_java_hash) return false;
                return derived(t->elem, prop);
            // Java's `ArrayDeque` has neither `hashCode` nor `compareTo`.
            case TypeKind::deque: return prop != p_java_hash && prop != p_order && derived(t->elem, prop);
            // Two slot maps are equal when the same handles reach equal values, and one is shown
            // as a map of handles to values.
            case TypeKind::slot_map: return (prop == p_equal || prop == p_display) && derived(t->elem, prop);
            // A handle is its two numbers.
            case TypeKind::handle: return prop != p_java_hash;
            case TypeKind::optional: case TypeKind::array: return prop != p_java_hash && derived(t->elem, prop);
            case TypeKind::map:
                return prop != p_hash && prop != p_order && prop != p_java_hash && derived(t->key, prop) && derived(t->elem, prop);
            case TypeKind::set: return prop != p_hash && prop != p_order && prop != p_java_hash && derived(t->elem, prop);
            case TypeKind::tuple:
                if (prop == p_java_hash) return false;
                for (const Type* e : t->elems) {
                    if (!derived(e, prop)) return false;
                }
                return true;
            case TypeKind::struct_: case TypeKind::enum_: break;
            default: return false;
        }
        if (t->is_result) return false;
        if (hand(t, prop)) return true;
        // Which of a C union's fields it holds isn't known.
        if (t->kind == TypeKind::struct_ && t->item->c_union) return false;
        // Java's `hashCode` of a class is what the class writes, so there's nothing to derive.
        if (prop == p_java_hash) return false;
        // A `Hash` of everything it holds could differ for values its own `Equal` calls equal.
        if (prop == p_hash && hand(t, p_equal)) return false;
        Derived& d = derived_[prop];
        auto it = d.known.find(t);
        if (it != d.known.end()) return it->second;
        if (t->generic && t->open) {
            std::uint32_t active_g = 0;
            for (const Type* x : d.active) active_g += x->generic == t->generic;
            if (active_g < 2) ensure_filled(t);
            else if (!is_filled(t)) return true;
        }
        // A type that holds itself, through a list, has the property while it's worked out. If it
        // turns out not to, what was worked out meanwhile may have leaned on that, so it's forgotten.
        std::size_t mark = d.order.size();
        d.known[t] = true;
        d.order.push_back(t);
        d.active.push_back(t);
        struct Pop { std::vector<const Type*>& v; ~Pop() { v.pop_back(); } } pop{d.active};
        bool ok = true;
        if (t->kind == TypeKind::struct_) {
            for (const FieldDecl& f : t->item->fields) {
                if (!f.resolved) {
                    // Still being resolved, so there's nothing to know yet.
                    for (std::size_t i = mark; i < d.order.size(); i++) d.known.erase(d.order[i]);
                    d.order.resize(mark);
                    return true;
                }
                ok = ok && derived(f.resolved, prop);
            }
        } else {
            for (const VariantDecl& v : t->item->variants) {
                for (const Type* x : v.types) ok = ok && derived(x, prop);
            }
        }
        if (!ok) {
            for (std::size_t i = mark + 1; i < d.order.size(); i++) d.known.erase(d.order[i]);
            d.order.resize(mark + 1);
        }
        d.known[t] = ok;
        return ok;
    }

    // The function a struct or an enum writes for a derived property, through an impl of its
    // interface in `std.core`, or null (D102). For a generic type with real arguments, it's the
    // instance, which the emitter calls in place of the derived one.
    Item* hand(const Type* ct, int prop) {
        if (!hand_ready_ || (ct->kind != TypeKind::struct_ && ct->kind != TypeKind::enum_)) return nullptr;
        auto key = std::make_pair(ct, prop);
        if (S_.parallel) {
            if (auto lit = local_hand_.find(key); lit != local_hand_.end()) return lit->second;
            {
                std::lock_guard<std::mutex> lock(S_.hand_mu);
                if (auto it = hand_.find(key); it != hand_.end()) {
                    local_hand_.emplace(key, it->second);
                    return it->second;
                }
            }
        } else if (auto it = hand_.find(key); it != hand_.end()) {
            return it->second;
        }
        Type* t = const_cast<Type*>(ct);
        Item* r = nullptr;
        if (auto found = impls_by_head_.find(head(t)); found != impls_by_head_.end()) {
            for (ImplInfo* info : found->second) {
                if (info->iface != prop_iface_[prop]) continue;
                Subst s;
                if (!unify(info->self, t, s, info->impl->type_params) || !bounds_hold(info->impl->type_params, s)) continue;
                auto m = info->members.find(prop_iface_[prop]->members[0]->name);
                if (m == info->members.end()) break;  // reported as missing
                mark_used(info->used);
                r = m->second;
                if (!r->type_params.empty() && !t->open) {
                    std::vector<Type*> args;
                    for (Type* p : r->type_params) args.push_back(s.at(p));
                    r = instance_fn(r, args, info->impl->self_type->span);
                }
                break;
            }
        }
        if (S_.parallel) {
            std::lock_guard<std::mutex> lock(S_.hand_mu);
            auto [it, inserted] = hand_.emplace(key, r);
            if (!inserted) r = it->second;
            if (r && !t->open && r->type_params.empty()) prog_.hand[prop][t] = r;
            local_hand_.emplace(key, r);
            return r;
        }
        hand_[key] = r;
        if (r && !t->open && r->type_params.empty()) prog_.hand[prop][t] = r;
        return r;
    }

    // `Hash` and `JavaHash` need `Equal`, since a map compares the keys it finds by their hash.
    void check_hand_written() {
        for (const auto& info : impl_infos_) {
            int prop = prop_of(info->iface);
            if ((prop != p_hash && prop != p_java_hash) || equatable(info->self)) continue;
            error(info->impl->self_type->span, std::string(prop == p_hash ? "`Hash`" : "`JavaHash`") + " needs `Equal`, which " +
                                                   name_of(info->self) + " doesn't have" + lacking(info->self, p_equal));
        }
    }

    // Why a type lacks a derived property, to end a message with: what inside it lacks it.
    std::string lacking(const Type* t, int prop) {
        std::unordered_set<const Type*> seen;
        const Type* leaf = lacking_part(t, prop, seen);
        if (!leaf) return "";
        static const char* const names[] = {"`Equal`", "`Display`", "`Hash`", "`Order`", "`JavaHash`"};
        if (leaf->kind == TypeKind::param) return "; give " + name_of(leaf) + " the bound " + names[prop];
        std::string why;
        if (prop == p_hash && leaf->kind == TypeKind::float_) why = ", and floats have no `Hash`, since `NaN` isn't equal to itself";
        if (prop == p_hash && leaf->kind == TypeKind::pointer) why = ", and pointers have no `Hash`, so a table's order can't depend on addresses";
        if (prop == p_hash && (leaf->kind == TypeKind::map || leaf->kind == TypeKind::set)) why = ", and maps and sets have no `Hash`";
        if (prop == p_hash && (leaf->kind == TypeKind::struct_ || leaf->kind == TypeKind::enum_)) {
            why = ", and " + name_of(leaf) + " has an `Equal` of its own, so it needs a `Hash` of its own that agrees with it";
        }
        if (prop == p_order && leaf->kind == TypeKind::float_) {
            why = ", and floats have no `Order`, since `NaN` is neither less than nor greater than anything; compare them with "
                  "`total_cmp`";
        }
        if (prop == p_order && leaf->kind == TypeKind::pointer) why = ", and pointers have no `Order`";
        if (prop == p_order && (leaf->kind == TypeKind::map || leaf->kind == TypeKind::set)) why = ", and maps and sets have no `Order`";
        if (leaf->kind == TypeKind::slot_map) why = std::string(", and a `SlotMap` has no ") + names[prop];
        // Java's `PriorityQueue` has neither `hashCode` nor `compareTo` (D113).
        if ((prop == p_hash || prop == p_order) && leaf->heap) why = std::string(", and a `PriorityQueue` has no ") + names[prop];
        if (prop == p_java_hash) {
            if (leaf->kind == TypeKind::float_) {
                why = ", and floats have no `JavaHash`: `==` on them isn't Java's `equals`, so they can't be keys";
            } else if (leaf->kind == TypeKind::struct_ || leaf->kind == TypeKind::enum_) {
                why = ", and a struct or an enum has the `JavaHash` it writes, as a Java class has the `hashCode` it writes: " +
                      q("impl JavaHash for " + std::string(leaf->name));
            } else if (leaf->heap) {
                why = ", and a `PriorityQueue` has no `JavaHash`, as Java's has no `hashCode` of its own";
            } else if (leaf->boxed) {
                why = ", and a " + box_word(leaf) + " has no `JavaHash`, since Java has no boxes to have one";
            } else if (leaf->kind != TypeKind::pointer) {
                why = ", and only numbers, `bool`, `char`, `rune`, text and lists have a `JavaHash` built in";
            }
        }
        if (leaf->kind == TypeKind::sender || leaf->kind == TypeKind::receiver || leaf->kind == TypeKind::thread) {
            why = std::string(", and ") + (leaf->kind == TypeKind::thread ? "a thread" : "an end of a queue") +
                  " is a handle to something two threads share, which isn't compared, shown, hashed or ordered";
        }
        if (leaf->kind == TypeKind::library) {
            why = ", and a library is a handle to code the program loaded, which isn't compared, shown, hashed or ordered";
        }
        // Two functions with the same code can be one in the program, so their addresses can't
        // tell them apart (D122).
        if (leaf->kind == TypeKind::fn_) why = ", and a function isn't compared, shown, hashed or ordered";
        if (leaf == t) return why;
        return ", since it holds " + name_of(leaf) + why;
    }

    const Type* lacking_part(const Type* t, int prop, std::unordered_set<const Type*>& seen) {
        if (derived(t, prop) || !seen.insert(t).second) return nullptr;
        // What Java's `hashCode` is built into goes only through a list.
        if (prop == p_java_hash && (t->kind != TypeKind::list || t->heap || t->boxed)) return t;
        if (t->heap && (prop == p_hash || prop == p_order)) return t;
        switch (t->kind) {
            case TypeKind::optional: case TypeKind::array: case TypeKind::list: return lacking_part(t->elem, prop, seen);
            case TypeKind::deque:
                if (prop == p_order) return t;
                return lacking_part(t->elem, prop, seen);
            case TypeKind::slot_map:
                if (prop != p_equal && prop != p_display) return t;
                return lacking_part(t->elem, prop, seen);
            case TypeKind::map:
                if (prop == p_hash || prop == p_order) return t;
                if (const Type* x = lacking_part(t->key, prop, seen)) return x;
                return lacking_part(t->elem, prop, seen);
            case TypeKind::set:
                if (prop == p_hash || prop == p_order) return t;
                return lacking_part(t->elem, prop, seen);
            case TypeKind::tuple:
                for (const Type* e : t->elems) {
                    if (const Type* x = lacking_part(e, prop, seen)) return x;
                }
                return nullptr;
            case TypeKind::struct_:
                if (prop == p_hash && hand(t, p_equal)) return t;
                if (!is_filled(t)) return nullptr;
                for (const FieldDecl& f : t->item->fields) {
                    if (!f.resolved) continue;
                    if (const Type* x = lacking_part(f.resolved, prop, seen)) return x;
                }
                return nullptr;
            case TypeKind::enum_:
                if (prop == p_hash && hand(t, p_equal)) return t;
                if (!is_filled(t)) return nullptr;
                for (const VariantDecl& v : t->item->variants) {
                    for (const Type* e : v.types) {
                        if (const Type* x = lacking_part(e, prop, seen)) return x;
                    }
                }
                return nullptr;
            default: return t;
        }
    }

    // A key of a map or a value of a set must have `Hash`, and one of Java's or fastutil's
    // tables `JavaHash`, which brings `Equal` (D105, D107). A linked table is Calx's own, so its
    // keys need `Hash` (D109). While types are still being resolved, the check waits, like the
    // bounds, since the key's fields may not be known yet.
    void check_key(const Type* key, Span span, TableKind table) {
        if (defer_bounds_) {
            deferred_keys_.push_back({key, span, table});
            return;
        }
        if (is_bad(key)) return;
        if (table == TableKind::sorted) {
            if (orderable(key)) return;
            error(span, name_of(key) + " can't be a key of a `SortedMap` or a `SortedSet`, since it has no `Order`" + lacking(key, p_order));
            return;
        }
        if (table == TableKind::java || table == TableKind::fastutil) {
            if (java_hashable(key)) return;
            error(span, name_of(key) + " can't be a key of " +
                            (table == TableKind::java ? "a `JavaHashMap` or a `JavaHashSet`" : "an `OpenHashMap` or an `OpenHashSet`") +
                            ", since it has no `JavaHash`" + lacking(key, p_java_hash));
            return;
        }
        if (hashable(key)) return;
        error(span, name_of(key) + " can't be a key of a map or a set, since it has no `Hash`" + lacking(key, p_hash));
    }

    // --- names -----------------------------------------------------------------------------

    enum class NameKind { none, local, item, type, builtin };

    bool failed_import(Name n) const { return scope_ && scope_->failed.count(n); }

    struct Resolved {
        NameKind kind = NameKind::none;
        Local* local = nullptr;
        Item* item = nullptr;
        Type* type = nullptr;
        Builtin builtin = Builtin::none;
    };

    Resolved resolve_name(Name n) {
        Resolved r;
        if (Local* l = find_local(n)) {
            r.kind = NameKind::local;
            r.local = l;
            return r;
        }
        if (Type* p = env_type(n)) {
            r.kind = NameKind::type;
            r.type = p;
            return r;
        }
        if (Item* it = find_item(n)) {
            if (is_type_item(it)) {
                r.kind = NameKind::type;
                r.type = it->declared;
                r.item = it;
            } else if (it->kind == ItemKind::type_alias && it->type_params.empty()) {
                // The type it names, as if that were written: `V.new()` and `V { x: 1 }` for
                // `type V = Vec2` (CLX-436).
                mark_used(it->used);
                named_in(it, checking_file());
                Type* t = resolve_alias(it);
                if (is_bad(t)) {
                    r.kind = NameKind::type;
                    r.type = T.error;
                    return r;
                }
                r.kind = NameKind::type;
                r.type = t;
                if (t->kind == TypeKind::struct_ || t->kind == TypeKind::enum_) r.item = t->item;
            } else {
                r.kind = NameKind::item;
                r.item = it;
            }
            return r;
        }
        // A name an import meant to bring in means nothing, even one that's built in, as `f32` is:
        // the import said what's wrong (CLX-207).
        if (failed_import(n)) return r;
        if (n == n_Self_ && current_impl_type_) {
            r.kind = NameKind::type;
            r.type = current_impl_type_;
            r.item = current_impl_type_->item;
            return r;
        }
        if (n == n_Ordering_) {
            r.kind = NameKind::type;
            r.item = ordering_item();
            r.type = r.item->declared;
            return r;
        }
        if (Type* t = primitive_name(n)) {
            r.kind = NameKind::type;
            r.type = t;
            return r;
        }
        std::string_view s = text(n);
        r.builtin = s == "print" ? Builtin::print
                    : s == "println" ? Builtin::println
                    : s == "eprint" ? Builtin::eprint
                    : s == "eprintln" ? Builtin::eprintln
                    : s == "panic" ? Builtin::panic
                    : s == "assert" ? Builtin::assert_
                    // Not reserved, as the others are: a `caller`, an `embed`, an `addr_of` or a
                    // `null_ptr` of the program's own comes first.
                    : s == "caller" ? Builtin::caller
                    : s == "embed" ? Builtin::embed
                    : s == "addr_of" ? Builtin::addr_of
                    : s == "null_ptr" ? Builtin::null_ptr
                                     : Builtin::none;
        if (r.builtin != Builtin::none) r.kind = NameKind::builtin;
        return r;
    }

    void use_item(Item* it) {
        if (it->origin) it = it->origin;  // using an instance uses its generic item
        if (fn_ != it && current_item_ != it && !(fn_ && fn_->origin == it)) mark_used(it->used);
        named_in(it, checking_file());
    }

    // `it` is named in code in `file`. Outside the code an attribute generated with it, that's the
    // use `Generated.require_use` asks for (CLX-713). An unknown place, 0, counts, so a name the
    // checker can't place is never reported as missing.
    static void named_in(Item* it, std::uint32_t file) {
        if (it->origin) it = it->origin;
        if (!it->require_message.empty() && (file == 0 || file != it->span.file)) mark_used(it->named_outside);
    }

    // The file of the code being checked: its function's, or its item's, or 0 when neither is set.
    std::uint32_t checking_file() const {
        const Item* at = fn_ ? fn_ : current_item_;
        return at ? at->span.file : 0;
    }

    // A constant by name. A `str` constant is a `String` where one is wanted, as its literal
    // would be, without copying the text.
    Type* const_ref(Expr* e, Item* c, Type* expected) {
        check_const(c);
        // An embedded file's bytes are the assembler's, so C can't build another constant from them.
        if (!c->embed_file.empty() && current_item_ && current_item_->kind == ItemKind::const_ && current_item_ != c) {
            error(e->span, "a constant can't be made from " + q(text(c->name)) + ", whose bytes are an embedded file's; "
                                                                                    "read it in a function");
        }
        e->ref = Ref::const_;
        e->item = c;
        e->is_const = true;
        if (c->value && c->value->has_bits) {
            e->has_bits = true;
            e->const_bits = c->value->const_bits;
            e->is_nan_const = c->value->is_nan_const;
        }
        if (c->declared == T.str && expected == T.string) return T.string;
        return c->declared;
    }

    // A type name with generic arguments, `Pair<i32, str>`, as an expression's start.
    // A generic type alias with the arguments written after it where a value goes, as in
    // `Tagged<i32>()` for `type Tagged<T> = Map<String, T>`: the type it names (CLX-436).
    Type* alias_value(Item* a, Slice<TypeExpr*> written, Span span) {
        mark_used(a->used);
        named_in(a, span.file);
        Type* body = resolve_alias(a);
        std::vector<Type*> args;
        if (!generic_args(a, written, span, args) || is_bad(body)) return T.error;
        return subst(body, binding(a->type_params, args));
    }

    // Whether a name is a type where a value goes: one a generic type alias names too, with the
    // arguments `type_of_name` takes.
    static bool names_a_type(const Resolved& r) {
        return r.kind == NameKind::type || (r.kind == NameKind::item && r.item->kind == ItemKind::type_alias);
    }

    Type* type_of_name(Expr* n, const Resolved& r) {
        if (r.kind == NameKind::item) return alias_value(r.item, n->parts->type_args, n->span);
        return type_of_name(n, r.type);
    }

    Type* type_of_name(Expr* n, Type* t) {
        if (n->parts->type_args.empty()) return t;
        if (!is_identity(t)) {
            error(n->parts->type_args[0]->span, name_of(t) + " doesn't take generic arguments");
            return T.error;
        }
        return generic_type(t->generic, n->parts->type_args, n->span);
    }

    // After inference: the instance of `g` that `s` gives, or an error if a parameter is unknown.
    Type* inferred_instance(Item* g, const Subst& s, Span span, const std::string& example) {
        std::vector<Type*> args;
        for (Type* p : g->type_params) {
            auto it = s.find(p);
            if (it == s.end()) {
                error(span, "can't tell what " + q(p->name) + " is in this " + q(text(g->name)) + "; give its types, as in " +
                                q(example) + ", or give the variable a type");
                return T.error;
            }
            args.push_back(it->second);
        }
        if (!check_bounds(g->type_params, args, span, q(text(g->name)))) return T.error;
        return instance_type(g, args);
    }

    Type* name_value(Expr* e, Type* expected) {
        Name n = e->kind == ExprKind::self ? n_self_ : e->path.parts[0];
        if (at_cursor(n)) {
            complete_name(false);
            return T.error;
        }
        if (complete_module_item(n)) return T.error;
        if (n == n_underscore_) {
            error(e->span, "`_` can only be assigned to, to discard a value: `_ = ...`");
            return T.error;
        }
        Resolved r = resolve_name(n);
        if (r.kind == NameKind::item && r.item->kind == ItemKind::fn) {
            use_item(r.item);
            return fn_value(e, r.item, expected);
        }
        if (!e->parts->type_args.empty() && !names_a_type(r)) {
            error(e->parts->type_args[0]->span, q(text(n)) + " doesn't take generic arguments here");
            return T.error;
        }
        switch (r.kind) {
            case NameKind::local:
                e->ref = Ref::local;
                e->local = r.local;
                r.local->used = true;
                note_capture(r.local);
                // What it stands for can change what it captures, so it's called one call at a time
                // (CLX-161), and a closure that names it changes what it changes.
                if (r.local->type && r.local->type->kind == TypeKind::param && r.local->type->call_mut) {
                    if (!par_.empty()) {
                        error(e->span, q(text(n)) + " can change what it captures, so it's called one call at a time, and a "
                                       "`parallel for` runs its iterations at once; use it outside the loop, or take it as `Fn`");
                    } else if (captured(r.local) && !change_capture(r.local, e)) {
                        error(e->span, q(text(n)) + " can change what it captures, so a closure that uses it changes it too, "
                                       "and can only be passed to a parameter with an `FnMut` bound");
                    }
                }
                return r.local->type;
            case NameKind::item:
                use_item(r.item);
                if (r.item->kind == ItemKind::const_) return const_ref(e, r.item, expected);
                if (r.item->kind == ItemKind::type_alias) {
                    error(e->span, q(text(n)) + " is a type, not a value");
                    return T.error;
                }
                error(e->span, q(text(n)) + " is an interface, not a value");
                return T.error;
            case NameKind::type:
                // A length parameter is a `usize`, a constant in each instance (CLX-323).
                if (r.type->kind == TypeKind::length) {
                    e->is_const = e->has_bits = true;
                    e->const_bits = r.type->length;
                    return T.usize;
                }
                if (r.type->length_param) return T.usize;
                if (is_bad(r.type)) return T.error;
                error(e->span, q(text(n)) + " is a type, not a value");
                return T.error;
            case NameKind::builtin:
                error(e->span, q(text(n)) + " can only be called");
                return T.error;
            case NameKind::none:
                if (e->kind == ExprKind::self) error(e->span, "`self` only exists in a method");
                else if (!failed_import(n) && !module_item_error(e->span, n) && !module_name_error(e->span, n, "a value")) {
                    // `List.new()`, `List.with_capacity(n)` and Rust's `Vec` (CLX-285).
                    std::string_view name = text(n);
                    std::string hint = name == "List" || name == "Vec"
                                           ? "; a list is `[]`, with its type on the variable, as in `var xs: List<u8> = []`, "
                                             "and `xs.reserve(n)` makes room for n"
                                           : "";
                    error(e->span, "unknown name " + q(name) + hint);
                }
                return T.error;
        }
        return T.error;
    }

    // `double` as a value (D122): the function, as a `fn(...)` with its parameters' types and
    // modes. A generic function's types come from `f<...>`, or from the type expected.
    Type* fn_value(Expr* e, Item* f, Type* expected, Subst s = {}) {
        check_signature(f);
        std::string_view n = text(f->name);
        if (f->track_caller) {
            error(e->span, q(n) + " is `@track_caller`, so it can only be called, since its panics name the place that called it");
            return T.error;
        }
        std::vector<Type*> params;
        std::vector<std::uint8_t> modes;
        for (const Param& p : f->params) {
            if (!p.local || is_bad(p.local->type)) return T.error;
            // A C function takes its values as C does, which a function value calls the way Calx does.
            if (f->is_extern && is_view_type(p.local->type)) {
                error(e->span, q(n) + " is a C function that takes " + a_type(p.local->type) +
                                   ", which C passes in a way a function value can't; wrap it in a Calx function");
                return T.error;
            }
            params.push_back(p.local->type);
            modes.push_back(static_cast<std::uint8_t>(p.mode));
        }
        if (!f->result_type || is_bad(f->result_type)) return T.error;
        // CLX-333: where C's function type is wanted, a C function, or one C calls, is its C address.
        if (expected && expected->kind == TypeKind::fn_ && expected->c_abi) {
            if (!f->is_extern && !f->export_c) {
                error(e->span, q(n) + " is a Calx function, and " + a_type(expected) + " is a C one; mark " + q(n) +
                                   " `@export_c`, so C can call it");
                return T.error;
            }
            e->ref = Ref::fn;
            e->item = f;
            return T.fn_of(params, modes, f->result_type, true, true);
        }
        Type* t = T.fn_of(params, modes, f->result_type, f->is_unsafe || f->is_extern);
        e->ref = Ref::fn;
        e->item = f;
        const Slice<Type*>& vars = f->type_params;
        if (vars.empty()) {
            if (!e->parts->type_args.empty()) error(e->parts->type_args[0]->span, q(n) + " isn't generic");
            return t;
        }
        // `f<...>` gives the types, and the lengths too or else the variable's type does.
        if (!e->parts->type_args.empty() && bind_written(f, n, e->parts->type_args, s) != Written::ok) return T.error;
        if (expected && expected->kind == TypeKind::fn_) {
            Subst trial = s;
            if (unify(t, expected, trial, vars)) s = std::move(trial);
        }
        std::vector<Type*> args;
        for (Type* p : vars) {
            auto it = s.find(p);
            if (it == s.end()) {
                error(e->span, "can't tell what " + q(p->name) + " is in " + q(n) + " as a value; " +
                                   (p->length_param ? std::string("give the variable a type, a `fn` whose array has the length")
                                                    : "give it, as in " + q(std::string(n) + "<...>") + ", or give the variable a type"));
                return T.error;
            }
            args.push_back(it->second);
        }
        if (!check_bounds(vars, args, e->span, q(n))) return T.error;
        t = subst(t, s);
        bool open = false;
        for (Type* a : args) open = open || a->open;
        if (!open) {
            if (f->plugin_entry && !plugin_types_ok(f, args, e->span)) return T.error;
            Item* inst = in_interface(f) ? impl_fn(f, args, e->span) : instance_fn(f, args, e->span);
            if (!inst) return T.error;
            e->item = inst;
        }
        return t;
    }

    // `f(x)`, where `f` is a function value (D122). The arguments follow the type's modes, as a
    // direct call's follow the parameters', but a function value's parameters have no names, and
    // none can be left out.
    // What a value of type `t` is called as, if it's a closure, or a generic parameter with an
    // `Fn` bound (CLX-98).
    static Type* callable(const Type* t) {
        if (t->kind == TypeKind::closure || t->kind == TypeKind::param) return t->call;
        return nullptr;
    }

    Type* value_call(Expr* e, Type* ft) {
        Expr* callee = e->callee;
        e->call = CallKind::value;
        if (ft->unsafe_fn) {
            if (unsafe_depth_ == 0) error(callee->span, "this is an `unsafe fn`, so calling it needs `unsafe`");
            unsafe_used_ = true;
        }
        std::size_t n = ft->elems.size();
        if (e->args.size() != n) {
            check_args(e);
            error(e->span, "this " + name_of(ft) + " takes " + std::to_string(n) + " argument" + (n == 1 ? "" : "s") + ", but " +
                               std::to_string(e->args.size()) + (e->args.size() == 1 ? " was given" : " were given"));
            return T.error;
        }
        std::vector<Expr*> ordered(n, nullptr);
        std::vector<bool> is_mut(n, false);
        bool ok = true;
        for (std::size_t i = 0; i < n; i++) {
            Arg& a = e->args[i];
            if (a.name) {
                error(a.span, "a function value's parameters have no names, so its arguments go in order");
                ok = false;
            }
            Type* got = check(a.value, ft->elems[i]);
            if (is_bad(got)) ok = false;
            if (ft->modes[i] == static_cast<std::uint8_t>(ParamMode::mut) && a.value->parts->to_dyn) {
                mut_dyn(a.value);
                is_mut[i] = true;
            } else if (ft->modes[i] == static_cast<std::uint8_t>(ParamMode::mut)) {
                if (!a.is_mut) {
                    error(a.value->span, "this function can change its argument " + std::to_string(i + 1) + ", so pass it as " +
                                             q("mut ...") + " to show that");
                    if (Local* root = place_root(a.value)) root->used = root->mutated = true;  // one error is enough
                } else if (Local* root = place_root(a.value)) {
                    require_writable(a.value, root, false);
                } else {
                    error(a.value->span, "only a variable can be passed as `mut`");
                }
                is_mut[i] = true;
            } else if (a.is_mut) {
                error(a.span, "this function doesn't change its argument " + std::to_string(i + 1) + "; remove `mut`");
            }
            ordered[i] = a.value;
        }
        distinct_muts(ordered, is_mut);
        e->ordered_args = ctx_.arena.copy(ordered);
        return ok ? ft->elem : T.error;
    }

    // D48: a value passed as `mut` can't be passed again in the same call, nor can any part of
    // it. Separate fields are separate values, so `mut w.blocks[k]` and `mut w.states[k]` can
    // go together; two elements of one list can't, since their indexes may be equal.
    void distinct_muts(const std::vector<Expr*>& ordered, const std::vector<bool>& is_mut) {
        std::size_t n = ordered.size();
        for (std::size_t i = 0; i < n; i++) {
            if (!is_mut[i] || !ordered[i]) continue;
            const Local* root = nullptr;
            SmallPath path;
            if (!place_path(ordered[i], root, path)) continue;
            for (std::size_t j = 0; j < n; j++) {
                if (j == i || !ordered[j]) continue;
                if (is_mut[j] && j < i) continue;  // the pair was checked from j's side
                if (mentions(ordered[j], root, &path)) {
                    error(ordered[j]->span, q(text(root->name)) + " is passed as `mut`, so it can't be used again in the same call");
                    note(ordered[i]->span, "it's passed as `mut` here");
                    break;
                }
            }
        }
    }

    // D48 for a closure that changes what it captures (CLX-161): the call takes each as a `mut`
    // argument, so no other argument can use it, nor any part of it.
    void changed_captures(const std::vector<Expr*>& ordered) {
        for (std::size_t i = 0; i < ordered.size(); i++) {
            const Expr* c = ordered[i];
            if (!c || c->kind != ExprKind::closure || !c->item) continue;
            for (const Local* l : c->item->changes) {
                for (std::size_t j = 0; j < ordered.size(); j++) {
                    if (j == i || !ordered[j] || !mentions(ordered[j], l)) continue;
                    error(ordered[j]->span, q(text(l->name)) + " is changed by the closure, so it can't be used again in the same call");
                    note(c->span, "the closure that changes it is here");
                    break;
                }
            }
        }
    }

    // --- operators ---------------------------------------------------------------------------

    static bool is_bitwise(Op op) { return op == Op::bit_and || op == Op::bit_or || op == Op::bit_xor; }
    static bool is_additive(Op op) { return op == Op::add || op == Op::sub; }

    // D63: mixtures whose precedence surprises people need parentheses.
    void check_mixing(Expr* e) {
        for (Expr* child : {e->lhs, e->rhs}) {
            if (!child || child->kind != ExprKind::binary || child->parens) continue;
            Op a = e->op, b = child->op;
            const char* msg = nullptr;
            if ((a == Op::log_or && b == Op::log_and) || (a == Op::log_and && b == Op::log_or)) {
                msg = "`and` and `or` together need parentheses to show which goes first";
            } else if (is_bitwise(a) && is_bitwise(b) && a != b) {
                msg = "`&`, `|` and `^` together need parentheses to show which goes first";
            } else if ((is_shift(a) && is_additive(b)) || (is_additive(a) && is_shift(b))) {
                msg = "a shift next to `+` or `-` needs parentheses to show which goes first";
            } else if ((a == Op::coalesce) != (b == Op::coalesce)) {
                msg = "`??` next to another operator needs parentheses to show which goes first";
            }
            if (msg) {
                error(child->span, msg);
                return;
            }
        }
    }

    Type* unary(Expr* e, Type* expected) {
        Expr* x = e->lhs;
        switch (e->op) {
            case Op::neg: {
                // `-128i8` is one literal, so it can reach the type's minimum.
                if (x->kind == ExprKind::int_lit) {
                    Type* t = int_literal(x, expected, true);
                    x->type = t;
                    copy_const(e, x);
                    return t;
                }
                if (x->kind == ExprKind::float_lit) {
                    Type* t = float_literal(x, expected, true);
                    x->type = t;
                    copy_const(e, x);
                    return t;
                }
                Type* t = check(x, expected && (is_numeric(expected) || is_simd(expected)) ? expected : nullptr);
                if (is_bad(t)) return t;
                // `-a` on a struct, an enum or a type parameter calls `Neg` (CLX-143).
                if (operator_type(t)) return operator_call(e, operator_index(Op::neg), t, expected);
                if ((is_int(t) || is_simd_int(t)) && !t->is_signed) {
                    error(e->span, "an unsigned " + name_of(t) + " can't be negated");
                    return T.error;
                }
                if (!is_numeric(t) && !is_simd(t)) {
                    error(e->span, "`-` needs a number or SIMD vector, not " + name_of(t));
                    return T.error;
                }
                if (x->has_bits && is_int(t)) {
                    auto v = static_cast<std::int64_t>(x->const_bits);
                    if (v == min_of(t)) {
                        error(e->span, "the constant overflows " + name_of(t) + "; use `wrapping_sub` from 0 if that's intended");
                        return T.error;
                    }
                    set_int(e, t, 0 - x->const_bits);
                } else if (x->is_const) {
                    e->is_const = true;
                    if (x->has_bits && is_float(t)) {
                        double d;
                        std::memcpy(&d, &x->const_bits, sizeof d);
                        d = -d;
                        e->has_bits = true;
                        std::memcpy(&e->const_bits, &d, sizeof d);
                    }
                }
                return t;
            }
            case Op::bit_not: {
                Type* t = check(x, expected && (is_int(expected) || is_simd_int(expected)) ? expected : nullptr);
                if (is_bad(t)) return t;
                if (t->kind == TypeKind::bool_) {
                    error(e->span, "`~` is for integers; negate a bool with `not`");
                    return T.error;
                }
                if (!is_int(t) && !is_simd_int(t)) {
                    error(e->span, "`~` needs an integer or integer SIMD vector, not " + name_of(t));
                    return T.error;
                }
                if (x->has_bits && is_int(t)) set_int(e, t, ~x->const_bits);
                return t;
            }
            case Op::log_not: {
                Type* t = check(x, T.bool_);
                if (!is_bad(t) && x->has_bits) set_bool(e, x->const_bits == 0);
                return T.bool_;
            }
            default: break;
        }
        return T.error;
    }

    void copy_const(Expr* to, const Expr* from) {
        to->is_const = from->is_const;
        to->has_bits = from->has_bits;
        to->const_bits = from->const_bits;
    }

    static std::int64_t min_of(const Type* t) {
        return t->bits == 64 ? INT64_MIN : -(std::int64_t{1} << (t->bits - 1));
    }

    int int_bits(const Type* t) const { return t->is_usize ? (is_32bit(S_.target) ? 32 : 64) : t->bits; }

    std::uint64_t int_max(const Type* t) const {
        int b = int_bits(t);
        if (t->is_signed) return (std::uint64_t{1} << (b - 1)) - 1;
        return b == 64 ? UINT64_MAX : (std::uint64_t{1} << b) - 1;
    }

    // Stores an integer constant, wrapped to the type's width.
    void set_int(Expr* e, const Type* t, std::uint64_t bits) {
        e->is_const = e->has_bits = true;
        int b = int_bits(t);
        if (b < 64) {
            std::uint64_t mask = (std::uint64_t{1} << b) - 1;
            bits &= mask;
            if (t->is_signed && (bits >> (b - 1)) & 1) bits |= ~mask;
        }
        e->const_bits = bits;
    }

    void set_bool(Expr* e, bool v) {
        e->is_const = e->has_bits = true;
        e->const_bits = v;
    }

    bool fits(const Type* t, std::int64_t v) const {
        IntRange r = source_range(t);
        if (v < 0) return static_cast<std::uint64_t>(0) - static_cast<std::uint64_t>(v) <= r.neg;
        return static_cast<std::uint64_t>(v) <= r.pos;
    }

    Type* binary(Expr* e, Type* expected) {
        check_mixing(e);
        Op op = e->op;
        if (op == Op::log_and || op == Op::log_or) {
            check(e->lhs, T.bool_);
            check(e->rhs, T.bool_);
            if (e->lhs->has_bits && e->rhs->has_bits) {
                bool a = e->lhs->const_bits, b = e->rhs->const_bits;
                set_bool(e, op == Op::log_and ? (a && b) : (a || b));
            }
            return T.bool_;
        }
        if (op == Op::coalesce) return coalesce(e, expected);
        bool compare = op == Op::eq || op == Op::ne || op == Op::lt || op == Op::le || op == Op::gt || op == Op::ge;
        if (compare) {
            bool ordered = op != Op::eq && op != Op::ne;
            FindTest test{e->lhs, e->rhs, op};
            if (test.call->kind == ExprKind::none_lit) std::swap(test.call, test.none);
            FindTest* saved = find_test_;
            if (!ordered && test.none->kind == ExprKind::none_lit) find_test_ = &test;
            Type* t = compare_pair(e->lhs, e->rhs);
            find_test_ = saved;
            if (is_bad(t)) return T.bool_;
            // `x == none` asks only whether there's a value, so it compares no values, and any
            // optional can: one holding a queue's end, or a type with no `==`.
            bool with_none = !ordered && t->kind == TypeKind::optional &&
                             (e->lhs->kind == ExprKind::none_lit || e->rhs->kind == ExprKind::none_lit);
            bool ok = is_numeric(t) || t->kind == TypeKind::char_ || t->kind == TypeKind::rune || with_none ||
                      (ordered ? orderable(t) : equatable(t));
            if (!ok) {
                if (ordered) {
                    error(e->span, "values of type " + name_of(t) + " can't be compared with " + q(op_text(op)) +
                                       lacking(t, p_order));
                } else {
                    error(e->span, "values of type " + name_of(t) + " can't be compared with " + q(op_text(op)) +
                                       lacking(t, false));
                }
                return T.bool_;
            }
            if (e->lhs->is_nan_const || e->rhs->is_nan_const) {
                error(e->span, std::string("comparing with NaN is always ") + (op == Op::ne ? "true" : "false") +
                                   "; use `.is_nan()`");
                return T.bool_;
            }
            // An enum's values are ordered as its variants are declared, whatever their values.
            if (e->lhs->has_bits && e->rhs->has_bits && !is_float(t) && !(ordered && t->kind == TypeKind::enum_)) fold_compare(e, t);
            else if (e->lhs->is_const && e->rhs->is_const) e->is_const = true;
            return T.bool_;
        }
        // Arithmetic, bitwise and shifts.
        Type* want = expected && (is_numeric(expected) || is_simd(expected)) ? expected : nullptr;
        Type* lt;
        Type* rt;
        int k = operator_index(op);
        if (is_shift(op)) {
            lt = check(e->lhs, want);
            rt = check(e->rhs, nullptr);
        } else if (is_untyped_literal(e->lhs) && !is_untyped_literal(e->rhs)) {
            // `1 + x` works like `x + 1`, as `check_pair` does, but `2.0 * v` can't call `v`'s `Mul`.
            rt = check(e->rhs, want);
            if (k >= 0 && operator_type(rt)) {
                check(e->lhs, nullptr);
                bool turns = op == Op::add || op == Op::mul;
                error(e->span, q(op_text(op)) + " calls " + q(text(n_op_iface_[k])) + " on the value on its left, and a " +
                                   "number can't implement it" +
                                   (turns ? "; put " + a_type(rt) + " first: " + q("x " + std::string(op_text(op)) + " " + literal_text(e->lhs))
                                          : std::string("")));
                return T.error;
            }
            lt = check(e->lhs, is_bad(rt) ? want : rt);
            if (is_bad(lt)) return T.error;
            lt = rt;
        } else {
            lt = check(e->lhs, want);
            // `a + b` on a struct, an enum or a type parameter calls `Add` (CLX-143).
            if (k >= 0 && operator_type(lt)) return operator_call(e, k, lt, expected);
            if (is_bad(lt)) {
                check(e->rhs, nullptr);
                return T.error;
            }
            rt = check(e->rhs, lt->kind == TypeKind::never ? nullptr : lt);
            if (lt->kind == TypeKind::never) lt = rt;
            if (is_bad(rt)) return T.error;
            rt = lt;
        }
        if (is_bad(lt) || is_bad(rt)) return T.error;
        return check_operands(op, e->span, lt, rt, e->rhs, e);
    }

    // An untyped number as it's written, for a message: `2.0`, `-1`.
    static std::string literal_text(const Expr* e) {
        if (e->kind == ExprKind::unary) return "-" + literal_text(e->lhs);
        if (e->kind == ExprKind::int_lit || e->kind == ExprKind::float_lit) return std::string(e->literal->digits);
        return "...";
    }

    // `a + b` or `-a` where `a` is a struct, an enum or a type parameter, already checked as `t`: a
    // call of the function of `Add` (or another of `kOperators`) that `t` implements for `b`'s
    // type. Both are passed as views, as any method's receiver and arguments are, so neither is
    // moved, and the result is new. `e` becomes the call, so the passes after this see a call.
    Type* operator_call(Expr* e, int k, Type* t, Type* expected) {
        Expr* recv = e->lhs;
        Expr* other = e->rhs;
        Name name = n_op_fn_[k];
        Expr* f = ctx_.arena.make<Expr>();
        f->kind = ExprKind::field;
        f->span = e->span;
        f->lhs = recv;
        f->member = name;
        std::string sign = op_text(e->op);
        e->kind = ExprKind::call;
        e->from_operator = true;
        e->callee = f;
        e->lhs = e->rhs = nullptr;
        if (other) {
            Arg a;
            a.value = other;
            a.span = other->span;
            e->args = ctx_.arena.copy(std::vector<Arg>{a});
        }
        Item* iface = op_iface_[k];
        e->add(ctx_.arena).only_interface = iface;
        Member mem = lookup(t, name, iface);
        if (!mem.fn) {
            if (t->kind == TypeKind::param) {
                error(e->span, name_of(t) + " has no " + q(sign) + "; give it a bound that does, such as " +
                                   q(std::string(t->name) + ": " + std::string(text(n_op_iface_[k])) + (other ? "<" + std::string(t->name) + ">" : "")));
            } else if (other) {
                error(e->span, name_of(t) + " has no " + q(sign) + "; implement " + q(std::string(text(n_op_iface_[k])) + "<T>") +
                                   " for it, where `T` is the type on the right");
            } else {
                error(e->span, name_of(t) + " has no " + q(sign) + "; implement " + q(text(n_op_iface_[k])) + " for it");
            }
            check_args(e);
            return T.error;
        }
        if (t->kind == TypeKind::param && !mem.ambiguous) e->add(ctx_.arena).only_interface = mem.iface;
        use_item(mem.fn);
        return fn_call(e, mem.fn, recv, expected, std::move(mem.s), {});
    }

    // The rules for `a op b` where `a` is a `lt` and `b` a `rt`, shared with compound assignment.
    // With `e`, also folds constants. Returns the result type.
    Type* check_operands(Op op, Span span, Type* lt, Type* rt, Expr* rhs, Expr* e = nullptr) {
        if (is_bad(lt) || is_bad(rt)) return T.error;
        std::string o = q(op_text(op));
        if (is_shift(op)) {
            if (is_simd_int(lt)) {
                bool vec_shift = is_simd_int(rt) && rt->length == lt->length && rt->bits == lt->bits;
                if (!is_int(rt) && !vec_shift) {
                    error(rhs->span, "a SIMD shift count must be an integer or a matching integer SIMD vector, not " + name_of(rt));
                    return T.error;
                }
                if (op == Op::ushr && !lt->is_signed) {
                    error(span, "`>>>` is the same as `>>` on an unsigned type; write `>>`");
                    return T.error;
                }
                if (is_int(rt) && rhs->has_bits) {
                    auto n = static_cast<std::int64_t>(rhs->const_bits);
                    bool negative = rt->is_signed && n < 0;
                    if (negative || rhs->const_bits >= lt->bits) {
                        error(rhs->span, "a constant shift count must be from 0 to " + std::to_string(lt->bits - 1) +
                                             " for " + name_of(lt));
                        return T.error;
                    }
                }
                return lt;
            }
            // `usize` shifts as the unsigned type of its width does, so `1 << 30` can be a byte
            // count. The narrower types don't: Java shifts them as an `int`, and here that's
            // written out, `i32(b) << 2`, as `u8(1) << 8` would otherwise be 0 (CLX-253).
            if (!(lt == T.i32 || lt == T.i64 || lt == T.u32 || lt == T.u64 || lt->is_usize)) {
                if (is_int(lt)) {
                    error(span, "shifts work on i32, i64, u32, u64 and usize; convert the " + name_of(lt) + " first, as Java does");
                } else {
                    error(span, o + " needs i32, i64, u32, u64 or usize on the left, not " + name_of(lt));
                }
                return T.error;
            }
            if (!is_int(rt)) {
                error(rhs->span, "a shift count must be an integer, not " + name_of(rt));
                return T.error;
            }
            if (op == Op::ushr && !lt->is_signed) {
                error(span, "`>>>` is the same as `>>` on an unsigned type; write `>>`");
                return T.error;
            }
            if (rhs->has_bits) {
                auto n = static_cast<std::int64_t>(rhs->const_bits);
                bool negative = rt->is_signed && n < 0;
                unsigned bits = static_cast<unsigned>(int_bits(lt));
                if (negative || rhs->const_bits >= bits) {
                    error(rhs->span, "a constant shift count must be from 0 to " + std::to_string(bits - 1) +
                                         " for " + name_of(lt) + ", since Java would mask it silently");
                    return T.error;
                }
                if (e && e->lhs->has_bits) fold_shift(e, lt, op, static_cast<unsigned>(rhs->const_bits));
            }
            return lt;
        }
        if (lt != rt) {
            error(span, o + " needs both sides to have the same type, but they're " + name_of(lt) + " and " + name_of(rt));
            return T.error;
        }
        if (is_bitwise(op)) {
            if (lt->kind == TypeKind::bool_) {
                error(span, std::string(o) + " is for integers; for bools use " +
                                (op == Op::bit_and ? "`and`" : op == Op::bit_or ? "`or`" : "`!=`"));
                return T.error;
            }
            if (!is_int(lt) && !is_simd_int(lt)) {
                if (is_simd(lt)) error(span, o + " needs integer SIMD vectors, not " + name_of(lt));
                else error(span, o + " needs integers, not " + name_of(lt));
                return T.error;
            }
        } else if (is_simd(lt)) {
            if (op == Op::rem) {
                error(span, "`%` isn't supported on SIMD vectors");
                return T.error;
            }
            if (op == Op::div && !is_simd_float(lt)) {
                error(span, "`/` is only supported on float SIMD vectors, not " + name_of(lt));
                return T.error;
            }
        } else if (!is_numeric(lt)) {
            error(span, o + " needs numbers, not " + name_of(lt));
            return T.error;
        }
        if ((op == Op::div || op == Op::rem) && is_int(lt) && rhs->has_bits && rhs->const_bits == 0) {
            error(rhs->span, "division by zero");
            return T.error;
        }
        if (e && e->lhs->has_bits && e->rhs->has_bits && is_int(lt)) {
            fold_int(e, lt, op);
        } else if (e && e->lhs->is_const && e->rhs->is_const) {
            e->is_const = true;
        }
        return lt;
    }

    void fold_int(Expr* e, Type* t, Op op) {
        std::uint64_t a = e->lhs->const_bits, b = e->rhs->const_bits;
        bool overflow = false;
        std::uint64_t r = 0;
        if (t->is_signed) {
            auto x = static_cast<std::int64_t>(a), y = static_cast<std::int64_t>(b);
            std::int64_t v = 0;
            switch (op) {
                case Op::add: overflow = __builtin_add_overflow(x, y, &v); break;
                case Op::sub: overflow = __builtin_sub_overflow(x, y, &v); break;
                case Op::mul: overflow = __builtin_mul_overflow(x, y, &v); break;
                case Op::div:
                    if (x == min_of(t) && y == -1) overflow = true;
                    else v = x / y;
                    break;
                case Op::rem: v = (y == -1) ? 0 : x % y; break;
                case Op::bit_and: v = x & y; break;
                case Op::bit_or: v = x | y; break;
                case Op::bit_xor: v = x ^ y; break;
                default: return;
            }
            if (!overflow && !fits(t, v)) overflow = true;
            r = static_cast<std::uint64_t>(v);
        } else {
            switch (op) {
                case Op::add: overflow = __builtin_add_overflow(a, b, &r); break;
                case Op::sub: overflow = __builtin_sub_overflow(a, b, &r); break;
                case Op::mul: overflow = __builtin_mul_overflow(a, b, &r); break;
                case Op::div: r = a / b; break;
                case Op::rem: r = a % b; break;
                case Op::bit_and: r = a & b; break;
                case Op::bit_or: r = a | b; break;
                case Op::bit_xor: r = a ^ b; break;
                default: return;
            }
            if (!overflow && r > int_max(t)) overflow = true;
        }
        if (overflow) {
            if (op == Op::div) {
                error(e->span, "this constant division overflows " + name_of(t) + ": it's MIN / -1");
            } else {
                error(e->span, "this constant expression overflows " + name_of(t) + "; use `wrapping_" +
                                   (op == Op::add ? "add" : op == Op::sub ? "sub" : "mul") + "` if wrapping is intended");
            }
            e->is_const = true;
            return;
        }
        set_int(e, t, r);
    }

    void fold_shift(Expr* e, Type* t, Op op, unsigned n) {
        std::uint64_t a = e->lhs->const_bits;
        int b = int_bits(t);
        std::uint64_t mask = b == 64 ? UINT64_MAX : (std::uint64_t{1} << b) - 1;
        std::uint64_t r;
        if (op == Op::shl) r = a << n;
        else if (op == Op::ushr || !t->is_signed) r = (a & mask) >> n;
        else r = static_cast<std::uint64_t>(static_cast<std::int64_t>(a) >> n);
        set_int(e, t, r);
    }

    void fold_compare(Expr* e, Type* t) {
        std::uint64_t a = e->lhs->const_bits, b = e->rhs->const_bits;
        int c;
        if (t->is_signed) {
            auto x = static_cast<std::int64_t>(a), y = static_cast<std::int64_t>(b);
            c = x < y ? -1 : x > y;
        } else {
            c = a < b ? -1 : a > b;
        }
        bool r = false;
        switch (e->op) {
            case Op::eq: r = c == 0; break;
            case Op::ne: r = c != 0; break;
            case Op::lt: r = c < 0; break;
            case Op::le: r = c <= 0; break;
            case Op::gt: r = c > 0; break;
            case Op::ge: r = c >= 0; break;
            default: break;
        }
        set_bool(e, r);
    }

    // --- fields and indexes ----------------------------------------------------------------

    Type* field(Expr* e, Type* expected) {
        if (!e->parts->type_args.empty()) {
            error(e->parts->type_args[0]->span, "generic arguments after a name with a `.` are for calling a method: `x.f<i32>()`");
            return T.error;
        }
        // `i32.MAX` and other names inside a type.
        if (e->lhs->kind == ExprKind::name) {
            Name lhs = e->lhs->path.parts[0];
            if (at_cursor(e->member) && (lhs == n_Thread_ || lhs == n_Library_) && !find_local(lhs) && !env_type(lhs)) {
                complete_member(lhs == n_Thread_ ? T.thread : T.library, true);
                return T.error;
            }
            Resolved r = resolve_name(lhs);
            if (names_a_type(r)) {
                Type* t = type_of_name(e->lhs, r);
                if (is_bad(t)) return T.error;
                e->lhs->ref = Ref::type;
                e->lhs->named_type = t;
                if (at_cursor(e->member)) {
                    complete_member(t, true);
                    return T.error;
                }
                return associated(e, t, expected);
            }
            if (at_cursor(e->member) && r.kind == NameKind::item && r.item->kind == ItemKind::interface) {
                Completion& c = *S_.check_opt.completion;
                c.place = Completion::Place::name;
                for (Item* m : r.item->members) {
                    if (m->kind == ItemKind::fn) c.found.push_back(item_candidate(m->name, m));
                }
                return T.error;
            }
        }
        place_lhs_ = e->lhs;
        Type* base = check(e->lhs, nullptr);
        return field_type(e, base);
    }

    Type* field_type(Expr* e, Type* base) {
        if (is_bad(base)) return T.error;
        if (at_cursor(e->member)) {
            complete_member(base, false);
            return T.error;
        }
        if (e->is_tuple_index) {
            if (base->kind != TypeKind::tuple) {
                error(e->span, name_of(base) + " has no numbered fields");
                return T.error;
            }
            if (e->parts->tuple_index >= base->elems.size()) {
                error(e->span, name_of(base) + " has no element " + std::to_string(e->parts->tuple_index));
                return T.error;
            }
            e->field_index = e->parts->tuple_index;
            return base->elems[e->parts->tuple_index];
        }
        if (base->kind == TypeKind::optional) {
            error(e->span, name_of(base) + " is an optional; read its field with `?.`, or unwrap it first");
            return T.error;
        }
        if (base->boxed) {
            if (e->member != n_value_) {
                error(e->span, name_of(base) + " has one field, " + q("value") + ", the value it holds: " +
                                   q(place_text(e->lhs) + ".value." + std::string(text(e->member))));
                return T.error;
            }
            // The box's one element, which is always there.
            Expr* zero = ctx_.arena.make<Expr>();
            zero->kind = ExprKind::int_lit;
            zero->span = e->span;
            zero->type = T.usize;
            zero->has_bits = true;
            zero->const_bits = 0;
            zero->is_const = true;
            e->kind = ExprKind::index;
            e->rhs = zero;
            e->box_value = true;
            ensure_filled(base->elem);
            return base->elem;
        }
        if (base->kind == TypeKind::struct_) {
            ensure_filled(base);
            Item* s = base->item;
            for (std::uint32_t i = 0; i < s->fields.size(); i++) {
                if (s->fields[i].name == e->member) {
                    e->field_index = i;
                    if (!field_visible(s, s->fields[i])) private_field(e->span, s, s->fields[i]);
                    if (s->c_union) {
                        if (unsafe_depth_ == 0) {
                            error(e->span, q(text(e->member)) + " is a field of " + name_of(base) + ", a C union, which can hold "
                                           "another of its fields, so using it needs `unsafe`");
                            return T.error;
                        }
                        unsafe_used_ = true;
                    }
                    return s->fields[i].resolved;
                }
            }
            if (lookup(base, e->member).fn) {
                error(e->span, q(text(e->member)) + " is a method; call it: " + q(std::string(text(e->member)) + "()"));
                return T.error;
            }
            error(e->span, name_of(base) + " has no field " + q(text(e->member)));
            return T.error;
        }
        error(e->span, name_of(base) + " has no fields");
        return T.error;
    }

    Type* associated(Expr* e, Type* t, Type* expected) {
        std::string_view m = text(e->member);
        // A data-less variant of a generic enum, `Either.Nothing`, takes its types from where it's used.
        if (t->kind == TypeKind::enum_ && is_identity(t)) {
            std::uint32_t i = find_variant(t, e->member);
            if (i != UINT32_MAX && t->item->variants[i].types.empty()) {
                if (expected && is_bad(expected)) return T.error;
                if (!expected || expected->generic != t->generic) {
                    error(e->span, "can't tell what types this " + q(text(t->generic->name)) + " has; give them, as in " +
                                       q(std::string(text(t->generic->name)) + "<...>." + std::string(m)) +
                                       ", or give the variable a type");
                    return T.error;
                }
                t = expected;
            }
        }
        if (is_int(t) && (m == "MIN" || m == "MAX")) {
            IntRange r = source_range(t);
            if (t->is_usize && m == "MAX") {
                error(e->span, "usize.MAX depends on the target; use u32.MAX or u64.MAX");
                return T.error;
            }
            set_int(e, t, m == "MIN" ? 0 - r.neg : r.pos);
            return t;
        }
        if (is_float(t)) {
            double v = 0;
            bool found = true;
            bool f32 = t == T.f32;
            if (m == "NAN") v = std::nan("");
            else if (m == "INFINITY") v = HUGE_VAL;
            else if (m == "NEG_INFINITY") v = -HUGE_VAL;
            else if (m == "MAX") v = f32 ? 3.4028234663852886e38 : 1.7976931348623157e308;
            else if (m == "MIN_POSITIVE") v = f32 ? 1.1754943508222875e-38 : 2.2250738585072014e-308;
            else found = false;
            if (found) {
                e->is_const = e->has_bits = true;
                std::memcpy(&e->const_bits, &v, sizeof v);
                e->is_nan_const = m == "NAN";
                return t;
            }
        }
        if (t->kind == TypeKind::enum_) {
            std::uint32_t i = find_variant(t, e->member);
            if (i != UINT32_MAX) {
                use_item(t->item);
                const VariantDecl& v = t->item->variants[i];
                if (!v.types.empty()) {
                    error(e->span, q(variant_text(t, i)) + " holds data; write " +
                                       q(variant_text(t, i) + (v.has_fields ? " { ... }" : "(...)")));
                    return T.error;
                }
                e->ref = Ref::variant;
                e->field_index = i;
                if (!t->has_data) {
                    e->is_const = e->has_bits = true;
                    e->const_bits = v.tag;
                }
                return t;
            }
        }
        Member mem = lookup(t, e->member, e->parts->only_interface);
        if (t->kind == TypeKind::param && mem.konst && !mem.ambiguous) e->add(ctx_.arena).only_interface = mem.iface;
        if (mem.ambiguous) {
            error(e->span, q(m) + " is in more than one interface " + name_of(t) + " implements");
            return T.error;
        }
        if (mem.konst) {
            if (t->kind == TypeKind::param) {
                // Its value is known only once there's a type for `T`, but it's a constant in
                // every instance, so it can be a field's default.
                e->is_const = true;
                return subst(mem.konst->declared, mem.s);
            }
            use_item(mem.konst);
            return const_ref(e, mem.konst, expected);
        }
        if (mem.fn) {
            // `Point.len` as a value: a method takes what it's called on first (D122).
            if (!member_visible(mem)) private_member(e->span, mem.fn);
            if (mem.fn && prop_of(mem.iface) >= 0) {
                error(e->span, called_by_name(mem.iface));
                return T.error;
            }
            use_item(mem.fn);
            return fn_value(e, mem.fn, expected, std::move(mem.s));
        }
        error(e->span, name_of(t) + (t->kind == TypeKind::enum_ ? " has no variant " : " has nothing named ") + q(m));
        return T.error;
    }

    Type* index_type(Expr* e, Type* base) {
        if (base->kind == TypeKind::slot_map) {
            // `m[h]`: the value a handle reaches, which panics when it's been removed (CLX-69).
            check(e->rhs, T.handle_of(base->elem));
            return base->elem;
        }
        if (base->kind == TypeKind::map) {
            // `m[key]`: the value of a key that's there. A `String` key can be a `str`.
            Type* look = lookup_key(base);
            Type* kt = check(e->rhs, look);
            if (!look && !is_bad(kt) && kt->kind != TypeKind::str && kt->kind != TypeKind::string) {
                error(e->rhs->span, "a `String` key is looked up with a `str` or a `String`, not " + a_type(kt));
            }
            return base->elem;
        }
        if (base->kind == TypeKind::set) {
            check(e->rhs, nullptr);
            error(e->span, "a set can't be indexed; ask whether it has a value with `contains`");
            return T.error;
        }
        if (base->boxed && !e->box_value) {
            check(e->rhs, nullptr);
            error(e->span, "a " + box_word(base) + " holds one value, which isn't indexed; it's " + q(place_text(e->lhs) + ".value"));
            return T.error;
        }
        if (base->heap) {
            check(e->rhs, nullptr);
            error(e->span, "a `PriorityQueue` can't be indexed, since only its least element has a place that means "
                           "anything; read it with `peek`, or go over the queue in a loop");
            return T.error;
        }
        Expr* outer_index = indexed_;
        indexed_ = e;
        Type* it = check(e->rhs, T.usize);
        indexed_ = outer_index;
        if (is_bad(base)) return T.error;
        if (base->kind == TypeKind::list || base->kind == TypeKind::deque) return base->elem;
        if (base->kind == TypeKind::simd) {
            if (!is_bad(it) && e->rhs->has_bits && e->rhs->const_bits >= base->length) {
                error(e->rhs->span, "index " + std::to_string(e->rhs->const_bits) + " is out of bounds for " + name_of(base));
            }
            return base->elem;
        }
        if (base->kind != TypeKind::array) {
            error(e->lhs->span, name_of(base) + " can't be indexed");
            return T.error;
        }
        if (base->size) e->sized_index = true;
        if (!is_bad(it) && !e->sized_index && e->rhs->has_bits && e->rhs->const_bits >= base->length) {
            error(e->rhs->span, "index " + std::to_string(e->rhs->const_bits) + " is out of bounds for " + name_of(base));
        }
        return base->elem;
    }

    // `s[a..b]`, `s[a..=b]`, `s[a..]`, `s[..b]` and `s[..]`: the text from byte `a` up to byte `b`,
    // which must be in order, in the text, and where runes start (D117). A `str`'s part is a
    // `str`, and a `String`'s is a `String`, which the emitter only copies where it's kept.
    Type* slice_type(Expr* e) {
        Type* base = check(e->lhs, nullptr);
        Expr* r = e->rhs;
        bool bad = is_bad(base);
        if (r->lhs) bad = is_bad(check(r->lhs, T.usize)) || bad;
        if (r->rhs) bad = is_bad(check(r->rhs, T.usize)) || bad;
        r->type = T.usize;
        bool elements = !is_bad(base) && (base->kind == TypeKind::list || base->kind == TypeKind::array);
        if (!r->rhs && r->inclusive) {
            error(r->span, elements ? "`..=` needs the index it goes up to" : "`..=` needs the byte it goes up to");
            bad = true;
        }
        if (bad) return T.error;
        if (base->kind != TypeKind::str && base->kind != TypeKind::string && !elements) {
            error(e->span, name_of(base) + " can't be sliced; text, lists and arrays can be");
            return T.error;
        }
        bool lo_known = !r->lhs || r->lhs->has_bits, hi_known = r->rhs && r->rhs->has_bits;
        std::uint64_t lo = r->lhs ? r->lhs->const_bits : 0;
        std::uint64_t hi = hi_known ? r->rhs->const_bits + (r->inclusive ? 1 : 0) : 0;
        if (lo_known && hi_known && lo > hi) {
            error(r->span, "the range starts after it ends");
            return T.error;
        }
        // `xs[a..b]` of a list or an array is a new list of copies of those elements (CLX-111).
        if (elements) {
            if (const Type* h = handle_inside(base->elem)) {
                error(e->span, "a slice copies the elements, and " + name_of(base->elem) + " can't be copied" +
                                   (h == base->elem ? "" : ", since it holds " + name_of(h)));
                return T.error;
            }
            if (base->size) e->sized_index = true;
            if (base->kind == TypeKind::array && !e->sized_index && hi_known && hi > base->length) {
                error(r->rhs->span, "index " + std::to_string(hi) + " is past the end of the array, which has " +
                                        std::to_string(base->length) + " elements");
                return T.error;
            }
            return T.list_of(base->elem);
        }
        // In a literal, the offsets are checked here.
        if (e->lhs->kind == ExprKind::string_lit && e->lhs->parts->interpolations.empty()) {
            std::string s;
            for (const StringPart& p : e->lhs->literal->parts) s += p.text;
            auto check_at = [&](std::uint64_t at, Expr* where) {
                if (at > s.size()) {
                    error(where->span, "byte " + std::to_string(at) + " is past the end of the text, which is " +
                                           std::to_string(s.size()) + " bytes long");
                    return false;
                }
                if (at < s.size() && (static_cast<unsigned char>(s[at]) & 0xC0) == 0x80) {
                    error(where->span, "byte " + std::to_string(at) + " is inside a rune, not where one starts");
                    return false;
                }
                return true;
            };
            if (r->lhs && lo_known && !check_at(lo, r->lhs)) return T.error;
            if (hi_known && !check_at(hi, r->rhs)) return T.error;
        }
        return base;
    }

    // --- optionals and tuples -------------------------------------------------------------------

    Type* tuple_literal(Expr* e, Type* expected) {
        if (e->parts->elems.empty()) return T.unit;
        if (e->parts->elems.size() < 2) {
            error(e->span, "a tuple needs at least two elements");
            for (Expr* x : e->parts->elems) check(x, nullptr);
            return T.error;
        }
        bool fit = expected && expected->kind == TypeKind::tuple && expected->elems.size() == e->parts->elems.size();
        std::vector<Type*> types;
        bool bad = false;
        for (std::size_t i = 0; i < e->parts->elems.size(); i++) {
            Type* t = check(e->parts->elems[i], fit ? expected->elems[i] : nullptr);
            if (t->kind == TypeKind::unit || t->kind == TypeKind::never) {
                error(e->parts->elems[i]->span, "a tuple can't hold " + name_of(t));
                bad = true;
            }
            bad = bad || is_bad(t);
            types.push_back(t);
        }
        if (bad) return T.error;
        return T.tuple_of(types);
    }

    Type* some_call(Expr* e, Type* expected) {
        e->call = CallKind::some;
        if (e->args.size() != 1 || e->args[0].name || e->args[0].is_mut) {
            error(e->span, "`some` takes one value");
            check_args(e);
            return T.error;
        }
        Type* want = expected && expected->kind == TypeKind::optional ? expected->elem : nullptr;
        Type* t = check(e->args[0].value, want);
        if (is_bad(t)) return T.error;
        if (t->kind == TypeKind::never) return want ? expected : T.error;
        e->is_const = e->args[0].value->is_const;
        return optional_type(t, e->span);
    }

    // `a ?? b`: the optional's value, or `b` when it's empty. `b` runs only then.
    Type* coalesce(Expr* e, Type* expected) {
        if (expected && (is_bad(expected) || expected->kind == TypeKind::never || expected->kind == TypeKind::unit)) {
            expected = nullptr;
        }
        Type* lhs_want = nullptr;
        if (expected) lhs_want = expected->kind == TypeKind::optional ? expected : T.optional_of(expected);
        Type* lt = check(e->lhs, lhs_want);
        if (is_bad(lt)) {
            check(e->rhs, nullptr);
            return T.error;
        }
        if (lt->kind != TypeKind::optional) {
            error(e->lhs->span, "`??` needs an optional on the left, but this is " + a_type(lt));
            check(e->rhs, nullptr);
            return T.error;
        }
        Type* rhs_want = expected;
        if (!rhs_want && e->rhs->kind == ExprKind::string_lit && lt->elem->kind == TypeKind::string) {
            rhs_want = lt->elem;  // a literal is a `String` where one is wanted
        } else if (!rhs_want && is_untyped_literal(e->rhs)) {
            // `none` or `some(...)` on the right chains to another optional, unless the value is
            // itself an optional (from generic code), where flattening is the only use: `r ?? none`.
            bool optional_literal = e->rhs->kind == ExprKind::none_lit || is_some_call(e->rhs);
            rhs_want = optional_literal && lt->elem->kind != TypeKind::optional ? lt : lt->elem;
        }
        Type* rt = check(e->rhs, rhs_want);
        if (is_bad(rt)) return T.error;
        if (rt->kind == TypeKind::never || rt == lt->elem) return lt->elem;
        if (rt == lt) return lt;
        error(e->rhs->span, "`??` needs " + a_type(lt->elem) + " or " + a_type(lt) + " on the right, not " +
                                a_type(rt));
        return T.error;
    }

    // `a?.b`: the field of the value, or `none`. A field that's already an optional isn't wrapped again.
    Type* optional_field(Expr* e) {
        Type* t = check(e->lhs, nullptr);
        if (is_bad(t)) return T.error;
        if (t->kind != TypeKind::optional) {
            error(e->span, "`?.` reads a field of an optional, but this is " + a_type(t) + "; write `.`");
            return T.error;
        }
        Type* ft = field_type(e, t->elem);
        if (is_bad(ft)) return T.error;
        return ft->kind == TypeKind::optional ? ft : optional_type(ft, e->span);
    }

    // `a?.m(args)` (CLX-282): the method's result, or `none`, as `a?.b` is a field's. It becomes
    // `if let v = a { v.m(args) } else { none }`, so it's checked, moved and emitted as that is,
    // and the `if` wraps the call in `some` once it knows the call's type (optional_call_result).
    Type* optional_call(Expr* e, Type* expected) {
        Expr* callee = e->callee;
        Name v = ctx_.names.intern("?" + std::to_string(next_optional_call_++));
        Expr* recv = ctx_.arena.make<Expr>();
        recv->kind = ExprKind::name;
        recv->span = callee->lhs->span;
        std::vector<Name> parts{v};
        recv->path.parts = ctx_.arena.copy(parts);
        recv->path.span = recv->span;
        Expr* f = ctx_.arena.make<Expr>();
        f->kind = ExprKind::field;
        f->span = callee->span;
        f->lhs = recv;
        f->member = callee->member;
        Expr* call = ctx_.arena.make<Expr>(*e, ctx_.arena);
        call->callee = f;
        Pattern* p = ctx_.arena.make<Pattern>();
        p->kind = PatternKind::binding;
        p->span = callee->lhs->span;
        p->name = v;
        Block* then = ctx_.arena.make<Block>();
        then->span = e->span;
        then->tail = call;
        Expr* none = ctx_.arena.make<Expr>();
        none->kind = ExprKind::none_lit;
        none->span = e->span;
        Block* nothing = ctx_.arena.make<Block>();
        nothing->span = e->span;
        nothing->tail = none;
        Expr* other = ctx_.arena.make<Expr>();
        other->kind = ExprKind::block;
        other->span = e->span;
        other->block = nothing;
        Expr* value = callee->lhs;
        e->kind = ExprKind::if_;
        e->callee = nullptr;
        e->args = {};
        if (e->parts->trailing) e->add(ctx_.arena).trailing = nullptr;
        e->add(ctx_.arena).let_pattern = p;
        e->cond = value;
        e->block = then;
        e->add(ctx_.arena).else_ = other;
        e->optional_call = true;
        return check_if(e, expected, false);
    }

    // After `a?.m(args)`'s call is checked, as an `if let`'s first block, with its type `t`: the
    // call in `some`, unless it's an optional already, which isn't wrapped again, and the `if`'s
    // `else` without its `none` if the call gives `()`, so the call is made or isn't. The call's
    // type, as the block gives it.
    Type* optional_call_result(Expr* e, Type* t) {
        if (t->kind == TypeKind::never || t->kind == TypeKind::optional) return t;
        // After an error in the call, the `none` would be a second one, of a type it can't tell.
        if (is_bad(t) || t->kind == TypeKind::unit) {
            e->parts->else_->block->tail = nullptr;
            return t;
        }
        Expr* call = e->block->tail;
        Expr* some = ctx_.arena.make<Expr>();
        some->kind = ExprKind::call;
        some->span = call->span;
        Expr* name = ctx_.arena.make<Expr>();
        name->kind = ExprKind::name;
        name->span = call->span;
        std::vector<Name> parts{ctx_.names.intern("some")};
        name->path.parts = ctx_.arena.copy(parts);
        name->path.span = call->span;
        some->callee = name;
        Arg a;
        a.value = call;
        a.span = call->span;
        std::vector<Arg> args{a};
        some->args = ctx_.arena.copy(args);
        some->call = CallKind::some;
        some->type = optional_type(t, call->span);
        e->block->tail = some;
        return some->type;
    }

    // --- literals of structs and arrays ------------------------------------------------------

    Type* struct_literal(Expr* e, Type* expected) {
        if (e->parts->type_path.parts.size() == 2) {
            Resolved r = resolve_name(e->parts->type_path.parts[0]);
            if (r.kind == NameKind::type && r.type->kind == TypeKind::enum_) {
                if (!e->parts->type_args.empty()) {
                    r.type = is_identity(r.type) ? generic_type(r.type->generic, e->parts->type_args, e->parts->type_path.span) : T.error;
                    if (is_bad(r.type)) {
                        for (FieldInit& f : e->parts->fields) if (f.value) check(f.value, nullptr);
                        return T.error;
                    }
                }
                std::uint32_t i = find_variant(r.type, e->parts->type_path.parts[1]);
                if (i != UINT32_MAX && r.type->item->variants[i].has_fields) return record_literal(e, r.type, i, expected);
                error(e->parts->type_path.span, i == UINT32_MAX ? name_of(r.type) + " has no variant " + q(text(e->parts->type_path.parts[1]))
                                                         : q(variant_text(r.type, i)) + " has no named fields");
                for (FieldInit& f : e->parts->fields) if (f.value) check(f.value, nullptr);
                return T.error;
            }
        }
        if (e->parts->type_path.parts.size() != 1) {
            error(e->parts->type_path.span, "unknown type " + q(path_text(e->parts->type_path)));
            return T.error;
        }
        Resolved r = resolve_name(e->parts->type_path.parts[0]);
        // `W<i32> { v: 1 }` for `type W<T> = Wrapper<T>`: the instance it names (CLX-436).
        bool alias_applied = false;
        if (r.kind == NameKind::item && r.item->kind == ItemKind::type_alias) {
            r.kind = NameKind::type;
            r.type = alias_value(r.item, e->parts->type_args, e->parts->type_path.span);
            alias_applied = true;
            if (is_bad(r.type)) {
                for (FieldInit& f : e->parts->fields) if (f.value) check(f.value, nullptr);
                return T.error;
            }
        }
        if (r.kind == NameKind::type && r.type->kind == TypeKind::enum_) {
            error(e->parts->type_path.span, "name the variant: " + q(std::string(r.type->name) + ".Variant { ... }"));
            for (FieldInit& f : e->parts->fields) if (f.value) check(f.value, nullptr);
            return T.error;
        }
        if (r.kind != NameKind::type || r.type->kind != TypeKind::struct_) {
            if (r.kind != NameKind::none || (!module_item_error(e->parts->type_path.span, e->parts->type_path.parts[0]) &&
                                             !module_name_error(e->parts->type_path.span, e->parts->type_path.parts[0], "a struct"))) {
                error(e->parts->type_path.span, q(path_text(e->parts->type_path)) + " isn't a struct");
            }
            for (FieldInit& f : e->parts->fields) {
                if (f.value) check(f.value, nullptr);
                else if (Local* l = find_local(f.name)) l->used = true;
            }
            return T.error;
        }
        Type* t = r.type;
        if (!alias_applied && !e->parts->type_args.empty()) {
            t = is_identity(t) ? generic_type(t->generic, e->parts->type_args, e->parts->type_path.span) : T.error;
            if (is_bad(t)) {
                if (!is_identity(r.type)) error(e->parts->type_args[0]->span, name_of(r.type) + " doesn't take generic arguments");
                for (FieldInit& f : e->parts->fields) if (f.value) check(f.value, nullptr);
                return T.error;
            }
        }
        ensure_filled(t);
        Item* s = t->item;
        use_item(s->origin ? s->origin : s);
        // `Pair { a: 1, b: "x" }`: the types come from the fields, or from where the value goes.
        bool infer = is_identity(t);
        Subst sub;
        Slice<Type*> vars = infer ? s->type_params : Slice<Type*>{};
        if (infer && expected && expected->generic == s) unify(t, expected, sub, vars);
        std::vector<Expr*> values(s->fields.size(), nullptr);
        std::vector<bool> given(s->fields.size(), false);
        std::vector<Expr*> order;  // the values in the order they're written, which is the order they run
        for (FieldInit& f : e->parts->fields) {
            if (at_cursor(f.name)) {
                complete_literal(e, t);
                return T.error;
            }
            std::uint32_t index = UINT32_MAX;
            for (std::uint32_t i = 0; i < s->fields.size(); i++) {
                if (s->fields[i].name == f.name) index = i;
            }
            Expr* v = f.value;
            if (!v) {
                // `Point { x, y }` takes the locals of those names.
                v = ctx_.arena.make<Expr>();
                v->kind = ExprKind::name;
                v->span = f.span;
                std::vector<Name> one{f.name};
                v->path.parts = ctx_.arena.copy(one);
                v->path.span = f.span;
                f.value = v;
            }
            if (index == UINT32_MAX) {
                error(f.span, q(is_identity(t) ? text(s->name) : t->name) + " has no field " + q(text(f.name)));
                if (v->kind != ExprKind::none_lit) check(v, nullptr);  // `none` alone would be a second error
                continue;
            }
            if (given[index]) {
                error(f.span, "field " + q(text(f.name)) + " is given twice");
                continue;
            }
            given[index] = true;
            if (!field_visible(s, s->fields[index])) private_field(f.span, s, s->fields[index]);
            if (s->fields[index].type) expect_written(v, s->fields[index].type);
            check_inferred(v, s->fields[index].resolved, sub, vars);
            values[index] = v;
        }
        bool missing = false;
        if (s->c_union && e->parts->fields.size() != 1) {
            error(e->span, q(text(s->name)) + " is a C union, which holds one field at a time, so give it one");
        }
        for (std::uint32_t i = 0; i < s->fields.size() && !s->c_union; i++) {
            if (!given[i] && !s->fields[i].default_value) {
                if (!field_visible(s, s->fields[i])) {
                    error(e->span, q(text(s->name)) + " can only be built in " + q(module_name(s->module)) + ", since its field " +
                                       q(text(s->fields[i].name)) + " is private there and has no default");
                } else {
                    error(e->span, "missing field " + q(text(s->fields[i].name)) + " in " + q(text(s->name)));
                }
                missing = true;
            }
        }
        e->add(ctx_.arena).elems = ctx_.arena.copy(values);
        if (infer && missing) return T.error;
        if (infer) return inferred_instance(s, sub, e->parts->type_path.span, std::string(text(s->name)) + "<...> { ... }");
        return t;
    }

    // Checks `v` against `want`, which can mention the parameters in `vars` that are being worked
    // out. A parameter `s` already gives becomes the expected type; one it doesn't is learned from `v`.
    Type* check_inferred(Expr* v, Type* want, Subst& s, const Slice<Type*>& vars) {
        if (vars.empty() || !mentions_any(want, vars)) return check(v, want);
        Type* w = subst(want, s);
        if (!unresolved(w, vars, s)) return check(v, w);
        // `[7, 8, 9]` for a `[i64; N]` whose `N` is still unknown: its elements are `i64`s, and
        // its length is the literal's (CLX-323).
        if (w->kind == TypeKind::array && w->size && !unresolved(w->elem, vars, s) && v->kind == ExprKind::array_lit &&
            !v->parts->repeat && !v->parts->elems.empty()) {
            Type* got = check(v, T.array_of(w->elem, v->parts->elems.size()));
            if (!is_bad(got) && !unify(want, got, s, vars)) {
                mismatch(v, subst(want, s), got);
                return T.error;
            }
            return got;
        }
        Type* got = check(v, nullptr);
        if (!is_bad(got) && !unify(want, got, s, vars)) {
            mismatch(v, subst(want, s), got);
            return T.error;
        }
        return got;
    }

    // `Shape.Rect { w: 1.0, h: 2.0 }`: like a struct literal, against the variant's fields.
    Type* record_literal(Expr* e, Type* t, std::uint32_t vi, Type* expected) {
        ensure_filled(t);
        use_item(t->item->origin ? t->item->origin : t->item);
        bool infer = is_identity(t);
        Subst sub;
        Slice<Type*> vars = infer ? t->item->type_params : Slice<Type*>{};
        if (infer && expected && expected->generic == t->generic) unify(t, expected, sub, vars);
        const VariantDecl& v = t->item->variants[vi];
        e->ref = Ref::variant;
        e->field_index = vi;
        std::vector<Expr*> values(v.fields.size(), nullptr);
        for (FieldInit& f : e->parts->fields) {
            std::uint32_t index = UINT32_MAX;
            for (std::uint32_t i = 0; i < v.fields.size(); i++) {
                if (v.fields[i].name == f.name) index = i;
            }
            if (!f.value) {
                Expr* x = ctx_.arena.make<Expr>();
                x->kind = ExprKind::name;
                x->span = f.span;
                std::vector<Name> one{f.name};
                x->path.parts = ctx_.arena.copy(one);
                x->path.span = f.span;
                f.value = x;
            }
            if (index == UINT32_MAX) {
                error(f.span, q(variant_text(t, vi)) + " has no field " + q(text(f.name)));
                check(f.value, nullptr);
                continue;
            }
            if (values[index]) {
                error(f.span, "field " + q(text(f.name)) + " is given twice");
                continue;
            }
            check_inferred(f.value, v.fields[index].resolved, sub, vars);
            values[index] = f.value;
        }
        bool missing = false;
        for (std::uint32_t i = 0; i < v.fields.size(); i++) {
            if (!values[i]) {
                error(e->span, "missing field " + q(text(v.fields[i].name)) + " in " + q(variant_text(t, vi)));
                missing = true;
            }
        }
        e->add(ctx_.arena).elems = ctx_.arena.copy(values);
        if (infer && missing) return T.error;
        if (infer) {
            return inferred_instance(t->generic, sub, e->parts->type_path.span,
                                     std::string(text(t->generic->name)) + "<...>." + std::string(text(v.name)) + " { ... }");
        }
        return t;
    }

    Type* array_literal(Expr* e, Type* expected) {
        if (expected && expected->boxed) {
            for (Expr* x : e->parts->elems) check(x, expected->elem);
            if (e->parts->repeat) check(e->parts->repeat, T.usize);
            error(e->span, "a " + box_word(expected) + " isn't written as a list; make it with " +
                               (expected->shared ? "`Shared(value)`" : "`Box(value)`"));
            return T.error;
        }
        if (expected && expected->heap) {
            for (Expr* x : e->parts->elems) check(x, expected->elem);
            if (e->parts->repeat) check(e->parts->repeat, T.usize);
            error(e->span, "a `PriorityQueue` isn't written as a list; make it with `PriorityQueue<T>()` and `push` each element");
            return T.error;
        }
        if (expected && expected->kind == TypeKind::slot_map) {
            for (Expr* x : e->parts->elems) check(x, expected->elem);
            if (e->parts->repeat) check(e->parts->repeat, T.usize);
            error(e->span, "a `SlotMap` isn't written as a list, since each value's handle comes from its `insert`; make it with "
                           "`SlotMap<T>()` and `insert` each value");
            return T.error;
        }
        if (expected && (expected->kind == TypeKind::list || expected->kind == TypeKind::deque)) return list_literal(e, expected);
        Type* want = expected && expected->kind == TypeKind::array ? expected->elem : nullptr;
        if (e->parts->repeat) {
            Type* elem = check(e->parts->elems[0], want);
            Type* n = check(e->parts->repeat, T.usize);
            if (is_bad(elem) || is_bad(n)) return T.error;
            if (!e->parts->repeat->has_bits) {
                // `[x; N]` in a generic function is `[T; N]` (CLX-323).
                if (e->parts->repeat->kind == ExprKind::name && e->parts->repeat->path.parts.size() == 1 && e->parts->repeat->parts->type_args.empty()) {
                    Type* p = env_type(e->parts->repeat->path.parts[0]);
                    if (p && p->length_param) return T.array_sized(elem, p);
                }
                error(e->parts->repeat->span, "the length of `[x; n]` must be a constant, or a length parameter such as `N`");
                return T.error;
            }
            if (e->parts->repeat->const_bits == 0) {
                error(e->parts->repeat->span, "an array holds at least one element; for none, use an empty list, " +
                                           q("List<" + std::string(elem->name) + ">()"));
                return T.error;
            }
            return T.array_of(elem, e->parts->repeat->const_bits);
        }
        if (e->parts->elems.empty()) {
            if (expected && is_bad(expected)) return T.error;
            if (!want) {
                error(e->span, "can't tell what this empty array holds; give it a type");
                return T.error;
            }
            return T.array_of(want, 0);
        }
        Type* elem = check(e->parts->elems[0], want);
        for (std::size_t i = 1; i < e->parts->elems.size(); i++) check(e->parts->elems[i], is_bad(elem) ? nullptr : elem);
        if (is_bad(elem)) return T.error;
        if (elem->kind == TypeKind::unit || elem->kind == TypeKind::never) {
            error(e->span, "an array can't hold " + name_of(elem));
            return T.error;
        }
        return T.array_of(elem, e->parts->elems.size());
    }

    // `[a, b]` where a list is expected. `[]` is an empty list, which allocates nothing.
    Type* list_literal(Expr* e, Type* list) {
        Type* want = list->elem;
        if (e->parts->repeat) {
            Type* elem = check(e->parts->elems[0], want);
            check(e->parts->repeat, T.usize);
            if (!is_bad(elem) && !is_copy(elem) && !instance_mode_) {
                error(e->parts->elems[0]->span, "`[x; n]` copies `x`, but " + name_of(elem) +
                                             " isn't `Copy`; push copies in a loop instead");
            }
            return list;
        }
        for (Expr* x : e->parts->elems) check(x, want);
        e->is_const = e->parts->elems.empty();
        return list;
    }

    // --- control flow ------------------------------------------------------------------------

    Type* check_if(Expr* e, Type* expected, bool stmt) {
        Type* a = nullptr;
        if (e->parts->let_pattern) {
            // `if let p = v`: the pattern's names are visible in the first block only.
            Pattern* p = e->parts->let_pattern;
            find_at_ = e->cond;
            Type* vt = handled(e->cond);
            find_at_ = nullptr;
            if (vt->kind == TypeKind::never) vt = T.error;
            if (e->optional_call && !is_bad(vt) && vt->kind != TypeKind::optional) {
                error(e->span, "`?.` calls a method of an optional, but this is " + a_type(vt) + "; write `.`");
                vt = T.error;
            }
            Type* pt = vt;
            if (vt->kind == TypeKind::optional) {
                e->let_unwraps = true;
                pt = vt->elem;
                if (reject_optional_pattern(p, e->from_while ? "`while let x = opt` already unwraps the optional; match its value directly"
                                                             : "`if let x = opt` already unwraps the optional; match its value directly")) {
                    pt = T.error;
                }
            }
            push_scope();
            const char* what = e->from_while ? "while let ... = mut" : "if let ... = mut";
            Local* root = e->by_mut && !is_bad(vt) ? part_view_place(e->cond, what) : nullptr;
            PartViews views{what, {}};
            // The names are views even after an error in the place, so changing them isn't a second one.
            if (e->by_mut) part_views_ = &views;
            bool pattern_ok = check_pattern(p, pt) && !is_bad(pt);
            if (pattern_ok && !e->let_unwraps && irrefutable(p, pt, nullptr)) {
                error(p->span, "this pattern matches every " + name_of(pt) +
                                   (e->from_while ? ", so the loop would never stop there; write `loop`, with `let` inside" : "; use `let`"));
            }
            part_views_ = nullptr;
            if (root) hold_part_views(root, e->cond, what);
            if (e->optional_call) {
                // The call's own type, which then says whether to wrap it.
                Expr* outer = optional_call_;
                optional_call_ = e;
                Type* t = check_block(e->block, nullptr, BlockUse::value);
                optional_call_ = outer;
                a = optional_call_result(e, t);
            } else {
                a = check_block(e->block, stmt ? nullptr : expected, stmt ? BlockUse::stmt : BlockUse::value);
            }
            if (root) release_part_views();
            if (root && pattern_ok && !is_bad(a)) part_views_changed(views, e->cond);
            pop_scope();
        } else {
            check_condition(e->cond);
            if (e->cond->kind == ExprKind::bool_lit && e->cond->bool_value) {
                error(e->cond->span, "this condition is always true");
            }
        }
        if (stmt) {
            if (!a) a = check_block(e->block, nullptr, BlockUse::stmt);
            if (!e->parts->else_) return T.unit;
            Type* b = e->parts->else_->kind == ExprKind::if_ ? check_if(e->parts->else_, nullptr, true)
                                                      : check_block(e->parts->else_->block, nullptr, BlockUse::stmt);
            e->parts->else_->type = b;
            return a->kind == TypeKind::never && b->kind == TypeKind::never ? T.never : T.unit;
        }
        if (!e->parts->else_) {
            if (!a) check_block(e->block, expected, BlockUse::value);
            error(e->span, "an `if` used as a value needs an `else`");
            return T.error;
        }
        if (!a) a = check_block(e->block, expected, BlockUse::value);
        Type* want = expected ? expected : (a->kind == TypeKind::never || is_bad(a) ? nullptr : a);
        Type* b = check(e->parts->else_, want);
        if (is_bad(a) || is_bad(b)) return T.error;
        if (a->kind == TypeKind::never) return b;
        return a;
    }

    Type* check_loop(Expr* e, Type* expected, bool stmt) {
        push_loop(!e->from_while, stmt, expected);
        e->add(ctx_.arena).loop_id = loops_.back().id;
        check_block(e->block, nullptr, BlockUse::stmt);
        LoopCtx loop = loops_.back();
        loops_.pop_back();
        if (!loop.has_break) return T.never;
        if (stmt) return T.unit;
        return loop.break_type ? loop.break_type : T.unit;
    }

    // --- match ------------------------------------------------------------------------------

    Type* check_match(Expr* e, Type* expected, bool stmt) {
        Type* st = handled(e->parts->scrutinee);
        if (st->kind == TypeKind::never) st = T.error;
        e->add(ctx_.arena).loop_id = next_loop_++;
        if (e->parts->arms.empty()) {
            error(e->span, "a `match` needs at least one arm");
            return T.error;
        }
        bool patterns_ok = !is_bad(st);
        Type* result = nullptr;
        bool all_never = true, any_bad = false;
        Local* root = e->by_mut && !is_bad(st) ? part_view_place(e->parts->scrutinee, "match mut") : nullptr;
        PartViews views{"match mut", {}};
        for (MatchArm& arm : e->parts->arms) {
            push_scope();
            if (e->by_mut) part_views_ = &views;
            patterns_ok = check_pattern(arm.pattern, st) && patterns_ok;
            part_views_ = nullptr;
            if (root) hold_part_views(root, e->parts->scrutinee, "match mut");
            if (arm.guard) check_condition(arm.guard);
            Type* t;
            if (stmt) {
                t = check_expr_stmt(arm.body, false);
            } else {
                t = check(arm.body, expected ? expected : result);
                if (!result && !is_bad(t) && t->kind != TypeKind::never) result = t;
            }
            if (root) release_part_views();
            if (is_bad(t)) any_bad = true;
            if (t->kind != TypeKind::never) all_never = false;
            pop_scope();
        }
        if (root && patterns_ok && !any_bad) part_views_changed(views, e->parts->scrutinee);
        if (patterns_ok) check_arms(e, st);
        if (stmt) return all_never ? T.never : T.unit;
        if (any_bad) return T.error;
        if (all_never) return T.never;
        return result ? result : T.error;
    }

    // `match mut place` and `if let p = mut place` (CLX-233): the root of `place`, which the code must
    // be able to change, or null after an error.
    Local* part_view_place(Expr* v, const char* what) {
        Local* root = place_root(v);
        if (!root) {
            error(v->span, q(what) + " changes the value where it is, so it matches a variable or a part of one, not a "
                                     "value made here; match without `mut`, or put the value in a `var` first");
            return nullptr;
        }
        require_writable(v, root, false);
        return root;
    }

    // While an arm runs, the place it matched is reached only through the names it bound, as a
    // `for ... in mut` loop's elements are.
    void hold_part_views(Local* root, Expr* place, const char* what) {
        LoopBorrow b{root, field_path(place), place};
        b.exclusive = true;
        b.by_match = what;
        loop_borrows_.push_back(b);
        mut_loops_++;
    }

    void release_part_views() {
        mut_loops_--;
        loop_borrows_.pop_back();
    }

    // A `match mut` that changes nothing through its names is a `match` that needn't be `mut`, as
    // a `var` never changed needn't be one (D63).
    void part_views_changed(const PartViews& views, const Expr* place) {
        for (const Local* l : views.names) {
            if (l->mutated) return;
        }
        error(place->span, std::string("nothing is changed through the names ") + q(views.what) +
                               " binds; match without `mut`");
    }

    // Reports arms that can never match, and a `match` that misses a case (D63).
    void check_arms(Expr* e, Type* st) {
        pool_.clear();
        std::vector<Row> rows;
        std::vector<Type*> types{st};
        for (MatchArm& arm : e->parts->arms) {
            Row q{reduce(arm.pattern)};
            if (!useful(rows, q, types, nullptr)) {
                error(arm.pattern->span, "this arm never matches: the arms before it cover every value it would");
            }
            if (!arm.guard) rows.push_back(q);
        }
        Row w;
        if (useful(rows, Row{wild()}, types, &w)) {
            Span at{e->span.file, e->span.begin, e->parts->scrutinee->span.end};
            error(at, "this `match` doesn't cover " + q(render(w[0], st)) + "; add an arm for it, or `_ =>` for the rest");
        }
    }

    // Whether the pattern matches every value of `t`. If not, `missing` gets one it misses.
    bool irrefutable(Pattern* p, Type* t, std::string* missing) {
        pool_.clear();
        std::vector<Row> rows{Row{reduce(p)}};
        Row w;
        if (!useful(rows, Row{wild()}, std::vector<Type*>{t}, missing ? &w : nullptr)) return true;
        if (missing) *missing = render(w[0], t);
        return false;
    }

    // --- patterns ----------------------------------------------------------------------------

    // Checks a pattern against a value of type `t`, and declares its names in the current scope.
    // Returns false after an error, when there's no point judging exhaustiveness.
    bool check_pattern(Pattern* p, Type* t) {
        p->type = t;
        if (is_bad(t)) {
            bind_names(p);
            return false;
        }
        switch (p->kind) {
            case PatternKind::wildcard: return true;
            case PatternKind::binding: {
                if (at_cursor(p->name)) {
                    complete_pattern(t);
                    return false;
                }
                if (t->kind == TypeKind::enum_) {
                    std::uint32_t i = find_variant(t, p->name);
                    if (i != UINT32_MAX) {
                        p->kind = PatternKind::variant;
                        use_item(t->item);
                        return check_variant_pattern(p, t, i);
                    }
                }
                std::string_view n = text(p->name);
                if (std::isupper(static_cast<unsigned char>(n[0]))) {
                    Resolved r = resolve_name(p->name);
                    if (r.kind == NameKind::item && r.item->kind == ItemKind::const_) return constant_pattern(p, t);
                    error(p->span, q(n) + " isn't " + (t->kind == TypeKind::enum_ ? "a variant of " + name_of(t) : std::string("a variant")) +
                                       "; a name that binds a value starts with a lowercase letter");
                    return false;
                }
                if (p->is_mut) {
                    error(p->span, part_views_ ? "each name `" + std::string(part_views_->what) +
                                                     "` binds is a `mut` view already; leave out this `mut`"
                                               : std::string("a pattern binds a copy; to change the value where it is, match it with "
                                                             "`match mut` or `if let ... = mut`, or copy it into a `var`"));
                }
                Local* l = new_local(p->name, t, p->span, pattern_var_);
                p->local = l;
                if (part_views_) {
                    // A `mut` view of this part of the place matched, which the arm changes it through.
                    l->is_view = true;
                    l->mode = ParamMode::mut;
                    l->is_part_view = true;
                    part_views_->names.push_back(l);
                }
                declare(l);
                return true;
            }
            case PatternKind::literal: return check_literal_pattern(p, t);
            case PatternKind::range: return check_range_pattern(p, t);
            case PatternKind::none:
                if (t->kind != TypeKind::optional) {
                    error(p->span, "`none` only matches an optional, and this is " + a_type(t));
                    return false;
                }
                p->variant = 0;
                return true;
            case PatternKind::tuple: {
                if (t->kind != TypeKind::tuple) {
                    error(p->span, "a tuple pattern can't match " + a_type(t));
                    bind_names(p);
                    return false;
                }
                if (p->elems.size() != t->elems.size()) {
                    error(p->span, name_of(t) + " has " + std::to_string(t->elems.size()) + " elements, but the pattern has " +
                                       std::to_string(p->elems.size()));
                    bind_names(p);
                    return false;
                }
                bool ok = true;
                for (std::size_t i = 0; i < p->elems.size(); i++) ok = check_pattern(p->elems[i], t->elems[i]) && ok;
                return ok;
            }
            case PatternKind::variant: {
                const Path& path = p->path;
                std::string_view first = text(path.parts[0]);
                if (path.parts.size() == 1 && first == "some") {
                    if (t->kind != TypeKind::optional) {
                        error(p->span, "`some` only matches an optional, and this is " + a_type(t));
                        bind_names(p);
                        return false;
                    }
                    if (p->elems.size() != 1) {
                        error(p->span, "`some` holds one value");
                        bind_names(p);
                        return false;
                    }
                    p->variant = 1;
                    return check_pattern(p->elems[0], t->elem);
                }
                if (path.parts.size() == 1 && (first == "ok" || first == "err")) {
                    if (!t->is_result) {
                        error(p->span, q(first) + " matches the result of a call that can fail, and this is " + a_type(t));
                        bind_names(p);
                        return false;
                    }
                    if (first == "ok" && t->item->variants[0].types.empty() && !p->elems.empty()) {
                        error(p->span, "`ok` holds nothing here, since the call returns no value: write `ok`");
                        bind_names(p);
                        return false;
                    }
                }
                if (path.parts.size() >= 2 && p->elems.empty()) {
                    Resolved r = resolve_name(path.parts[0]);
                    if (r.kind == NameKind::type && r.type->kind != TypeKind::enum_) return constant_pattern(p, t);
                }
                if (t->kind != TypeKind::enum_) {
                    error(p->span, q(path_text(path)) + " can't match " + a_type(t));
                    bind_names(p);
                    return false;
                }
                std::uint32_t i = variant_of_path(path, t, p->span);
                if (i == UINT32_MAX) {
                    bind_names(p);
                    return false;
                }
                return check_variant_pattern(p, t, i);
            }
            case PatternKind::record: return check_record_pattern(p, t);
            case PatternKind::or_: {
                bool ok = true, bound = false;
                for (Pattern* a : p->elems) {
                    if (binds_lowercase(a)) {
                        // Once, and its names declared once, however many alternatives bind.
                        if (!bound) {
                            error(a->span, "a pattern with `|` can't bind names yet; give each case its own arm");
                            bind_names(a);
                        }
                        bound = true;
                        ok = false;
                        continue;
                    }
                    ok = check_pattern(a, t) && ok;
                }
                return ok;
            }
        }
        return false;
    }

    // Whether the pattern has a name that would bind a value.
    bool binds_lowercase(const Pattern* p) const {
        if (p->kind == PatternKind::binding) return !std::isupper(static_cast<unsigned char>(text(p->name)[0]));
        for (const Pattern* x : p->elems) if (binds_lowercase(x)) return true;
        for (const FieldPattern& f : p->fields) if (!f.pattern || binds_lowercase(f.pattern)) return true;
        return false;
    }

    // `LIMIT` or `i32.MAX` in a pattern: a constant, matched as its value is.
    bool constant_pattern(Pattern* p, Type* t) {
        Expr* e = ctx_.arena.make<Expr>();
        e->kind = ExprKind::name;
        e->span = p->span;
        std::vector<Name> first{p->path.parts[0]};
        e->path.parts = ctx_.arena.copy(first);
        e->path.span = p->span;
        for (std::size_t i = 1; i < p->path.parts.size(); i++) {
            Expr* f = ctx_.arena.make<Expr>();
            f->kind = ExprKind::field;
            f->span = p->span;
            f->lhs = e;
            f->member = p->path.parts[i];
            e = f;
        }
        p->kind = PatternKind::literal;
        p->value = e;
        return check_literal_pattern(p, t);
    }

    // The variant a pattern's path names: `Circle` or `Shape.Circle`, for the enum `t`.
    std::uint32_t variant_of_path(const Path& path, Type* t, Span span) {
        Name v;
        if (at_cursor(path.parts[0])) {
            complete_pattern(t);
            return UINT32_MAX;
        }
        if (path.parts.size() == 2) {
            Resolved r = resolve_name(path.parts[0]);
            if (r.kind == NameKind::none && module_item_error(span, path.parts[0])) return UINT32_MAX;
            if (r.kind != NameKind::type || !names_type(r.type, t)) {
                error(span, q(text(path.parts[0])) + " isn't " + name_of(t) + ", the type being matched");
                return UINT32_MAX;
            }
            v = path.parts[1];
            if (at_cursor(v)) {
                S_.check_opt.completion->place = Completion::Place::name;
                complete_variants(t);
                return UINT32_MAX;
            }
        } else if (path.parts.size() == 1) {
            v = path.parts[0];
        } else {
            error(span, "unknown variant " + q(path_text(path)));
            return UINT32_MAX;
        }
        std::uint32_t i = find_variant(t, v);
        if (i == UINT32_MAX) error(span, name_of(t) + " has no variant " + q(text(v)));
        else use_item(t->item);
        return i;
    }

    bool check_variant_pattern(Pattern* p, Type* t, std::uint32_t i) {
        ensure_filled(t);
        p->variant = i;
        const VariantDecl& v = t->item->variants[i];
        if (v.has_fields) {
            error(p->span, q(variant_text(t, i)) + " has named fields; match it with " + q(variant_text(t, i) + " { ... }"));
            bind_names(p);
            return false;
        }
        if (p->elems.size() != v.types.size()) {
            if (v.types.empty()) {
                error(p->span, q(variant_text(t, i)) + " holds no data; match it without parentheses");
            } else {
                error(p->span, q(variant_text(t, i)) + " holds " + std::to_string(v.types.size()) +
                                   (v.types.size() == 1 ? " value" : " values") + ", but the pattern has " +
                                   std::to_string(p->elems.size()));
            }
            bind_names(p);
            return false;
        }
        bool ok = true;
        for (std::size_t k = 0; k < p->elems.size(); k++) ok = check_pattern(p->elems[k], v.types[k]) && ok;
        return ok;
    }

    bool check_record_pattern(Pattern* p, Type* t) {
        Slice<FieldDecl> fields;
        std::string what;
        if (t->kind == TypeKind::enum_) {
            std::uint32_t i = variant_of_path(p->path, t, p->span);
            if (i == UINT32_MAX) {
                bind_names(p);
                return false;
            }
            const VariantDecl& v = t->item->variants[i];
            if (!v.has_fields) {
                error(p->span, q(variant_text(t, i)) + (v.types.empty() ? " holds no data; match it without braces"
                                                                       : " holds unnamed values; match it with " +
                                                                             q(variant_text(t, i) + "(...)")));
                bind_names(p);
                return false;
            }
            p->variant = i;
            fields = v.fields;
            what = variant_text(t, i);
        } else if (t->kind == TypeKind::struct_) {
            Resolved r;
            if (at_cursor(p->path.parts[0])) complete_pattern(t);
            if (p->path.parts.size() == 1) r = resolve_name(p->path.parts[0]);
            if (r.kind != NameKind::type || !names_type(r.type, t)) {
                error(p->span, q(path_text(p->path)) + " isn't " + name_of(t) + ", the type being matched");
                bind_names(p);
                return false;
            }
            use_item(t->item);
            if (t->item->c_union) {
                error(p->span, name_of(t) + " is a C union, which holds one field at a time, so a pattern can't take it apart; "
                                   "read the field it holds in `unsafe`");
                bind_names(p);
                return false;
            }
            // CLX-332: taking it apart would leave nothing for its `drop` to run on.
            if (drop_of(t)) {
                error(p->span, name_of(t) + " has a `drop`, which runs on the whole value, so a pattern can't take it apart; "
                                            "read its fields instead");
                bind_names(p);
                return false;
            }
            ensure_filled(t);
            fields = t->item->fields;
            what = t->name;
        } else {
            error(p->span, "a pattern with fields can't match " + a_type(t));
            bind_names(p);
            return false;
        }
        std::vector<bool> seen(fields.size(), false);
        bool ok = true;
        for (FieldPattern& f : p->fields) {
            std::uint32_t index = UINT32_MAX;
            for (std::uint32_t i = 0; i < fields.size(); i++) {
                if (fields[i].name == f.name) index = i;
            }
            if (index == UINT32_MAX || seen[index]) {
                error(f.span, index == UINT32_MAX ? q(what) + " has no field " + q(text(f.name))
                                                  : "field " + q(text(f.name)) + " is matched twice");
                if (f.pattern) bind_names(f.pattern);
                ok = false;
                continue;
            }
            seen[index] = true;
            f.index = index;
            if (t->kind == TypeKind::struct_ && !field_visible(t->item, fields[index])) {
                private_field(f.span, t->item, fields[index]);
                ok = false;
            }
            if (!f.pattern) {
                Pattern* b = ctx_.arena.make<Pattern>();
                b->kind = PatternKind::binding;
                b->span = f.span;
                b->name = f.name;
                f.pattern = b;
            }
            ok = check_pattern(f.pattern, fields[index].resolved) && ok;
        }
        if (!p->has_rest) {
            for (std::uint32_t i = 0; i < fields.size(); i++) {
                if (!seen[i]) {
                    if (t->kind == TypeKind::struct_ && !field_visible(t->item, fields[i])) {
                        error(p->span, q(what) + " has a private field, so a pattern matching it outside " +
                                           q(module_name(t->item->module)) + " must end with `..`");
                    } else {
                        error(p->span, "the pattern leaves out field " + q(text(fields[i].name)) +
                                           "; match it, or end with `..` to skip the rest");
                    }
                    return false;
                }
            }
        }
        return ok;
    }

    bool check_literal_pattern(Pattern* p, Type* t) {
        if (is_float(t)) {
            error(p->span, "match a float with comparisons in an `if`; NaN and -0.0 make float patterns misleading");
            return false;
        }
        bool text = t->kind == TypeKind::str || t->kind == TypeKind::string;
        if (!(is_integral(t) || t->kind == TypeKind::bool_ || text)) {
            error(p->span, "a literal can't match " + a_type(t));
            check(p->value, nullptr);
            return false;
        }
        Type* lt = check(p->value, t);
        if (is_bad(lt)) return false;
        if (text) {
            // A `str` constant matches as its literal.
            Expr* v = p->value;
            while ((v->kind == ExprKind::name || v->kind == ExprKind::field) && v->ref == Ref::const_ && v->item->value) {
                v = v->item->value;
            }
            if (v->kind != ExprKind::string_lit || !v->parts->interpolations.empty()) {
                error(p->value->span, "a string pattern must be a string literal or a `str` constant");
                return false;
            }
            p->value = v;
            return true;
        }
        if (!p->value->has_bits) {
            error(p->value->span, "a pattern must be a constant");
            return false;
        }
        return true;
    }

    bool check_range_pattern(Pattern* p, Type* t) {
        if (!is_integral(t)) {
            error(p->span, "a range pattern matches integers and characters, not " + name_of(t));
            return false;
        }
        Type* a = check(p->value, t);
        Type* b = check(p->end, t);
        if (is_bad(a) || is_bad(b)) return false;
        if (!p->value->has_bits || !p->end->has_bits) {
            error(p->span, "a range pattern's ends must be constants");
            return false;
        }
        std::uint64_t lo = rank(t, p->value->const_bits), hi = rank(t, p->end->const_bits);
        if (p->inclusive ? lo > hi : lo >= hi) {
            error(p->span, "this range is empty");
            return false;
        }
        return true;
    }

    // After an error, declares a pattern's names anyway, so their uses aren't reported again.
    void bind_names(Pattern* p) {
        if (!p) return;
        if (p->kind == PatternKind::binding) {
            std::string_view n = text(p->name);
            if (n.empty() || std::isupper(static_cast<unsigned char>(n[0]))) return;
            Local* l = new_local(p->name, T.error, p->span, false);
            l->used = l->reassigned = l->mutated = true;
            p->local = l;
            declare(l);
            return;
        }
        if (p->kind == PatternKind::or_) {
            if (!p->elems.empty()) bind_names(p->elems[0]);
            return;
        }
        for (Pattern* x : p->elems) bind_names(x);
        for (FieldPattern& f : p->fields) {
            if (f.pattern) {
                bind_names(f.pattern);
            } else {
                Local* l = new_local(f.name, T.error, f.span, false);
                l->used = l->reassigned = l->mutated = true;
                declare(l);
            }
        }
    }

    // --- exhaustiveness ----------------------------------------------------------------------
    // Maranget's usefulness algorithm, on patterns reduced to constructors. An integer or
    // character is split into intervals, so ranges can cover a type completely.

    struct DPat {
        enum Kind : std::uint8_t { wild, ctor, range, str, alt } kind = wild;
        std::uint32_t index = 0;      // a variant, `false` 0 and `true` 1, `none` 0 and `some` 1
        std::vector<DPat*> args;
        std::uint64_t lo = 0, hi = 0;  // range: inclusive, as ranks
        std::string_view string;
    };
    using Row = std::vector<DPat*>;

    DPat* make_dpat(DPat::Kind kind) {
        pool_.push_back(std::make_unique<DPat>());
        pool_.back()->kind = kind;
        return pool_.back().get();
    }
    DPat* wild() { return make_dpat(DPat::wild); }

    // Integers and characters as unsigned numbers in the same order, so intervals compare simply.
    static std::uint64_t rank(const Type* t, std::uint64_t bits) {
        return t->is_signed ? bits ^ (std::uint64_t{1} << 63) : bits;
    }
    static std::uint64_t unrank(const Type* t, std::uint64_t r) {
        return t->is_signed ? r ^ (std::uint64_t{1} << 63) : r;
    }

    // The values of an integral type, as intervals of ranks. A rune can't be a surrogate.
    std::vector<std::pair<std::uint64_t, std::uint64_t>> domain(const Type* t) const {
        if (t->kind == TypeKind::rune) return {{0, 0xD7FF}, {0xE000, 0x10FFFF}};
        IntRange r = source_range(t);
        if (t->is_signed) return {{rank(t, 0 - r.neg), rank(t, r.pos)}};
        return {{0, r.pos}};
    }

    DPat* reduce(Pattern* p) {
        Type* t = p->type;
        switch (p->kind) {
            case PatternKind::wildcard:
            case PatternKind::binding: return wild();
            case PatternKind::literal: {
                if (t->kind == TypeKind::bool_) {
                    DPat* d = make_dpat(DPat::ctor);
                    d->index = static_cast<std::uint32_t>(p->value->const_bits);
                    return d;
                }
                if (t->kind == TypeKind::str || t->kind == TypeKind::string) {
                    DPat* d = make_dpat(DPat::str);
                    for (const StringPart& part : p->value->literal->parts) {
                        if (!part.is_expr) d->string = part.text;
                    }
                    return d;
                }
                DPat* d = make_dpat(DPat::range);
                d->lo = d->hi = rank(t, p->value->const_bits);
                return d;
            }
            case PatternKind::range: {
                DPat* d = make_dpat(DPat::range);
                d->lo = rank(t, p->value->const_bits);
                d->hi = rank(t, p->end->const_bits) - (p->inclusive ? 0 : 1);
                return d;
            }
            case PatternKind::none: return make_dpat(DPat::ctor);
            case PatternKind::variant: {
                DPat* d = make_dpat(DPat::ctor);
                d->index = p->variant;
                for (Pattern* x : p->elems) d->args.push_back(reduce(x));
                return d;
            }
            case PatternKind::record: {
                DPat* d = make_dpat(DPat::ctor);
                d->index = t->kind == TypeKind::enum_ ? p->variant : 0;
                std::size_t n = ctor_types(t, d->index).size();
                for (std::size_t i = 0; i < n; i++) d->args.push_back(wild());
                for (FieldPattern& f : p->fields) d->args[f.index] = reduce(f.pattern);
                return d;
            }
            case PatternKind::tuple: {
                DPat* d = make_dpat(DPat::ctor);
                for (Pattern* x : p->elems) d->args.push_back(reduce(x));
                return d;
            }
            case PatternKind::or_: {
                DPat* d = make_dpat(DPat::alt);
                for (Pattern* x : p->elems) d->args.push_back(reduce(x));
                return d;
            }
        }
        return wild();
    }

    // A row starting with `A | B` stands for a row for each alternative.
    static void expand(const Row& r, std::vector<Row>& out) {
        if (r[0]->kind != DPat::alt) {
            out.push_back(r);
            return;
        }
        for (DPat* a : r[0]->args) {
            Row n = r;
            n[0] = a;
            expand(n, out);
        }
    }

    // How many constructors a type has, or -1 for one with too many to list.
    static int ctor_count(const Type* t) {
        switch (t->kind) {
            case TypeKind::enum_: return static_cast<int>(t->item->variants.size());
            case TypeKind::optional: case TypeKind::bool_: return 2;
            case TypeKind::tuple: case TypeKind::struct_: return 1;
            default: return -1;
        }
    }

    // The types a constructor holds.
    std::vector<Type*> ctor_types(const Type* t, std::uint32_t c) const {
        switch (t->kind) {
            case TypeKind::enum_: {
                const VariantDecl& v = t->item->variants[c];
                return std::vector<Type*>(v.types.begin(), v.types.end());
            }
            case TypeKind::optional: return c == 1 ? std::vector<Type*>{t->elem} : std::vector<Type*>{};
            case TypeKind::tuple: return std::vector<Type*>(t->elems.begin(), t->elems.end());
            case TypeKind::struct_: {
                std::vector<Type*> out;
                for (const FieldDecl& f : t->item->fields) out.push_back(f.resolved);
                return out;
            }
            default: return {};
        }
    }

    static bool covers(const DPat* h, const DPat* c) {
        switch (h->kind) {
            case DPat::wild: return true;
            case DPat::ctor: return c->kind == DPat::ctor && h->index == c->index;
            case DPat::range: return c->kind == DPat::range && h->lo <= c->lo && c->hi <= h->hi;
            case DPat::str: return c->kind == DPat::str && h->string == c->string;
            case DPat::alt: return false;  // expanded before this is asked
        }
        return false;
    }

    // Whether `q` matches some value no row matches. If so, `witness` gets such a value.
    bool useful(const std::vector<Row>& rows, const Row& q, const std::vector<Type*>& types, Row* witness) {
        if (q.empty()) {
            if (!rows.empty()) return false;
            if (witness) witness->clear();
            return true;
        }
        for (const Row& r : rows) {
            if (r[0]->kind != DPat::alt) continue;
            std::vector<Row> expanded;
            for (const Row& x : rows) expand(x, expanded);
            return useful(expanded, q, types, witness);
        }
        if (q[0]->kind == DPat::alt) {
            for (DPat* a : q[0]->args) {
                Row n = q;
                n[0] = a;
                if (useful(rows, n, types, witness)) return true;
            }
            return false;
        }
        Type* t = types[0];
        ensure_filled(t);
        std::vector<Type*> rest(types.begin() + 1, types.end());
        Row qrest(q.begin() + 1, q.end());
        DPat* h = q[0];
        if (h->kind == DPat::ctor || h->kind == DPat::str) return useful_ctor(rows, h, qrest, t, rest, witness);
        if (is_integral(t)) {
            for (auto [lo, hi] : split(rows, t, h)) {
                DPat* c = make_dpat(DPat::range);
                c->lo = lo;
                c->hi = hi;
                if (useful_ctor(rows, c, qrest, t, rest, witness)) return true;
            }
            return false;
        }
        int n = ctor_count(t);
        std::vector<bool> used(n > 0 ? static_cast<std::size_t>(n) : 0, false);
        for (const Row& r : rows) {
            if (n > 0 && r[0]->kind == DPat::ctor) used[r[0]->index] = true;
        }
        bool complete = n > 0 && std::all_of(used.begin(), used.end(), [](bool b) { return b; });
        if (complete) {
            for (int c = 0; c < n; c++) {
                DPat* k = make_dpat(DPat::ctor);
                k->index = static_cast<std::uint32_t>(c);
                for (std::size_t i = 0; i < ctor_types(t, k->index).size(); i++) k->args.push_back(wild());
                if (useful_ctor(rows, k, qrest, t, rest, witness)) return true;
            }
            return false;
        }
        // Some constructor isn't covered: only rows starting with a wildcard can match it.
        std::vector<Row> d;
        for (const Row& r : rows) {
            if (r[0]->kind == DPat::wild) d.push_back(Row(r.begin() + 1, r.end()));
        }
        Row w;
        if (!useful(d, qrest, rest, witness ? &w : nullptr)) return false;
        if (witness) {
            DPat* k = wild();
            if (n > 0) {
                k = make_dpat(DPat::ctor);
                while (used[k->index]) k->index++;
                for (std::size_t i = 0; i < ctor_types(t, k->index).size(); i++) k->args.push_back(wild());
            }
            witness->clear();
            witness->push_back(k);
            witness->insert(witness->end(), w.begin(), w.end());
        }
        return true;
    }

    bool useful_ctor(const std::vector<Row>& rows, DPat* c, const Row& qrest, Type* t, const std::vector<Type*>& rest,
                     Row* witness) {
        std::vector<Type*> sub = c->kind == DPat::ctor ? ctor_types(t, c->index) : std::vector<Type*>{};
        std::size_t arity = sub.size();
        std::vector<Row> srows;
        for (const Row& r : rows) {
            DPat* h = r[0];
            if (!covers(h, c)) continue;
            Row n;
            if (h->kind == DPat::wild) {
                for (std::size_t i = 0; i < arity; i++) n.push_back(wild());
            } else if (h->kind == DPat::ctor) {
                n = h->args;
            }
            n.insert(n.end(), r.begin() + 1, r.end());
            srows.push_back(std::move(n));
        }
        Row nq;
        if (c->kind == DPat::ctor) nq = c->args;
        while (nq.size() < arity) nq.push_back(wild());
        nq.insert(nq.end(), qrest.begin(), qrest.end());
        std::vector<Type*> ntypes = sub;
        ntypes.insert(ntypes.end(), rest.begin(), rest.end());
        Row w;
        if (!useful(srows, nq, ntypes, witness ? &w : nullptr)) return false;
        if (witness) {
            DPat* k = make_dpat(c->kind);
            k->index = c->index;
            k->lo = c->lo;
            k->hi = c->hi;
            k->string = c->string;
            k->args.assign(w.begin(), w.begin() + static_cast<std::ptrdiff_t>(arity));
            witness->clear();
            witness->push_back(k);
            witness->insert(witness->end(), w.begin() + static_cast<std::ptrdiff_t>(arity), w.end());
        }
        return true;
    }

    // The values `h` stands for (the whole domain for a wildcard), cut into intervals at every
    // boundary of the ranges in the column, so each interval is covered by a range or not at all.
    std::vector<std::pair<std::uint64_t, std::uint64_t>> split(const std::vector<Row>& rows, const Type* t, const DPat* h) {
        std::vector<std::pair<std::uint64_t, std::uint64_t>> base;
        for (auto [lo, hi] : domain(t)) {
            if (h->kind == DPat::range) {
                lo = std::max(lo, h->lo);
                hi = std::min(hi, h->hi);
                if (lo > hi) continue;
            }
            base.push_back({lo, hi});
        }
        std::vector<std::uint64_t> cuts;
        for (const Row& r : rows) {
            if (r[0]->kind != DPat::range) continue;
            cuts.push_back(r[0]->lo);
            if (r[0]->hi != UINT64_MAX) cuts.push_back(r[0]->hi + 1);
        }
        std::sort(cuts.begin(), cuts.end());
        cuts.erase(std::unique(cuts.begin(), cuts.end()), cuts.end());
        std::vector<std::pair<std::uint64_t, std::uint64_t>> out;
        for (auto [lo, hi] : base) {
            std::uint64_t start = lo;
            for (std::uint64_t c : cuts) {
                if (c > start && c <= hi) {
                    out.push_back({start, c - 1});
                    start = c;
                }
            }
            out.push_back({start, hi});
        }
        return out;
    }

    // A value a witness stands for, as Calx source.
    std::string render(const DPat* d, const Type* t) const {
        if (d->kind == DPat::wild) return "_";
        auto all_wild = [&] {
            for (const DPat* a : d->args) if (a->kind != DPat::wild) return false;
            return true;
        };
        switch (t->kind) {
            case TypeKind::bool_: return d->index ? "true" : "false";
            case TypeKind::optional: return d->index == 0 ? "none" : "some(" + render(d->args[0], t->elem) + ")";
            case TypeKind::enum_: {
                const VariantDecl& v = t->item->variants[d->index];
                std::string name = variant_text(t, d->index);
                if (v.types.empty()) return name;
                if (v.has_fields) {
                    if (all_wild()) return name + " { .. }";
                    std::string s = name + " {";
                    for (std::size_t i = 0; i < d->args.size(); i++) {
                        s += (i ? ", " : " ") + std::string(text(v.fields[i].name)) + ": " + render(d->args[i], v.types[i]);
                    }
                    return s + " }";
                }
                std::string s = name + "(";
                for (std::size_t i = 0; i < d->args.size(); i++) s += (i ? ", " : "") + render(d->args[i], v.types[i]);
                return s + ")";
            }
            case TypeKind::tuple: {
                std::string s = "(";
                for (std::size_t i = 0; i < d->args.size(); i++) s += (i ? ", " : "") + render(d->args[i], t->elems[i]);
                return s + ")";
            }
            case TypeKind::struct_: {
                if (all_wild()) return std::string(t->name) + " { .. }";
                std::string s = std::string(t->name) + " {";
                for (std::size_t i = 0; i < d->args.size(); i++) {
                    s += (i ? ", " : " ") + std::string(text(t->item->fields[i].name)) + ": " +
                         render(d->args[i], t->item->fields[i].resolved);
                }
                return s + " }";
            }
            default: break;
        }
        if (d->kind == DPat::range) {
            auto all = domain(t);
            if (all.size() == 1 && d->lo == all[0].first && d->hi == all[0].second) return "_";
            if (d->lo == d->hi) return render_value(t, d->lo);
            return render_value(t, d->lo) + "..=" + render_value(t, d->hi);
        }
        return "_";
    }

    std::string render_value(const Type* t, std::uint64_t r) const {
        std::uint64_t bits = unrank(t, r);
        if (t->kind == TypeKind::char_ || t->kind == TypeKind::rune) {
            if (bits >= 0x20 && bits < 0x7F && bits != '\\' && bits != '\'') return "'" + std::string(1, static_cast<char>(bits)) + "'";
            char buf[16];
            std::snprintf(buf, sizeof buf, "'\\u{%llx}'", static_cast<unsigned long long>(bits));
            return buf;
        }
        IntRange range = source_range(t);
        if (t->is_signed && bits == 0 - range.neg) return std::string(t->name) + ".MIN";
        if (bits == range.pos && !t->is_usize) return std::string(t->name) + ".MAX";
        if (t->is_signed) return std::to_string(static_cast<std::int64_t>(bits));
        return std::to_string(bits);
    }

    // --- closures (CLX-98) ----------------------------------------------------------------
    //
    // A closure is a function of its own, checked where it's written, among the locals around
    // it. Those it names are its captures, which it reads where they are, through their
    // addresses, so it can't change them, and it's never stored, returned or sent: it's only ever
    // an argument, to a parameter whose type is a generic one with a bound `Fn(A) -> R`, which
    // each closure has an instance of, as Rust's `impl Fn` has. One that captures nothing can be
    // a plain `fn(...)` value too.

    // The closures being checked, innermost last.
    std::vector<ClosureCtx> closures_;
    // What the next closure checked is given to: std.panic's `isolate` (1) or `isolate_unsafe` (3),
    // or a plugin's call, std.plugin's `Heap.run`, `Instance.start` or `Instance.read` (4, CLX-74).
    std::uint8_t isolate_next_ = 0;

    // Whether a closure being checked is given to `isolate` or a plugin's call, which can't use
    // `unsafe`: from the innermost out to the first that isn't inside it (CLX-535). Gives what it's
    // given to, or 0.
    std::uint8_t in_isolate() const {
        for (std::size_t k = closures_.size(); k-- > 0;) {
            if (closures_[k].isolate == 1 || closures_[k].isolate == 4) return closures_[k].isolate;
        }
        return 0;
    }

    // Whether `l`, captured, is captured by a closure given to `isolate` or `isolate_unsafe`.
    bool isolate_captures(const Local* l) const {
        std::size_t at = visible_index(l);
        for (std::size_t k = closures_.size(); k-- > 0 && at < closures_[k].mark;) {
            if (closures_[k].isolate) return true;
        }
        return false;
    }

    // Where `l` is in `visible_`, or `visible_.size()` if it isn't there.
    std::size_t visible_index(const Local* l) const {
        for (std::size_t i = visible_.size(); i-- > 0;) {
            if (visible_[i] == l) return i;
        }
        return visible_.size();
    }

    // `l` was named in the closures being checked: each one it's from outside of captures it.
    void note_capture(Local* l) {
        if (closures_.empty()) return;
        std::size_t at = visible_index(l);
        if (at == visible_.size()) return;
        l->captured = true;
        for (std::size_t k = closures_.size(); k-- > 0;) {
            ClosureCtx& c = closures_[k];
            if (at >= c.mark) break;  // its own, and so the inner ones'
            if (std::find(c.captures.begin(), c.captures.end(), l) == c.captures.end()) c.captures.push_back(l);
        }
    }

    // Whether `l` is from outside the innermost closure being checked, which can only read it.
    bool captured(const Local* l) const {
        if (closures_.empty()) return false;
        std::size_t at = visible_index(l);
        return at < closures_.back().mark;
    }

    // `l`, captured, is changed in the closures being checked. Passed to an `FnMut` bound, a
    // closure can change what it captures, which the call then takes as a `mut` argument
    // (CLX-161), so each closure that captures it must be one: false if one isn't. Otherwise each
    // records that it changes it.
    bool change_capture(Local* l, Expr* place) {
        std::size_t at = visible_index(l);
        for (std::size_t k = closures_.size(); k-- > 0 && at < closures_[k].mark;) {
            if (!closures_[k].may_change) return false;
        }
        for (std::size_t k = closures_.size(); k-- > 0 && at < closures_[k].mark;) {
            closures_[k].writes.push_back(place);
            std::vector<Local*>& ch = closures_[k].changed;
            if (std::find(ch.begin(), ch.end(), l) == ch.end()) ch.push_back(l);
        }
        return true;
    }

    // `|a, b| body`, the closure `e`, given what its parameters are, and what it gives back, or
    // null to take its body's type: its function, checked, with `e->item` set to it. `fn_value`
    // makes it a plain `fn(...)`, which can't capture anything.
    Item* closure_fn(Expr* e, const std::vector<Type*>& params, Type* result, bool fn_value, bool may_change = false) {
        auto* it = ctx_.arena.make<Item>();
        it->kind = ItemKind::fn;
        it->span = e->span;
        it->name_span = e->span;
        it->name = n_closure_;
        it->module = scope_->module;
        it->is_closure = true;
        it->closure_in = fn_;
        it->plain = fn_value;
        it->checked_signature = true;
        it->used = true;
        e->item = it;
        std::vector<Param> ps(e->parts->params.begin(), e->parts->params.end());
        if (ps.size() != params.size()) {
            error(e->span, "this closure takes " + std::to_string(ps.size()) + " parameter" + (ps.size() == 1 ? "" : "s") +
                               ", but " + std::to_string(params.size()) + (params.size() == 1 ? " is" : " are") + " wanted");
        }
        for (std::size_t i = 0; i < ps.size(); i++) {
            Param& p = ps[i];
            Type* t = i < params.size() ? params[i] : T.error;
            if (p.type) {
                Type* written = resolve_type(p.type);
                if (!is_bad(written) && !is_bad(t) && written != t) {
                    error(p.type->span, "this parameter is " + a_type(t) + " here, not " + a_type(written));
                }
                if (is_bad(t)) t = written;
            }
            if (p.mode != ParamMode::read) {
                error(p.span, "a closure's parameters are only read, so they can't be `mut`; change a copy in its body");
            }
            auto* l = ctx_.arena.make<Local>();
            l->name = p.name;
            l->type = t;
            l->span = p.span;
            l->is_param = true;
            l->mode = ParamMode::read;
            l->is_view = is_view_type(t);
            p.local = l;
            p.mode = ParamMode::read;
        }
        it->params = ctx_.arena.copy(ps);
        // Its body is checked here, among the locals around it, but `return`, `break`,
        // `continue`, `try` and `fail` don't leave it.
        std::uint8_t isolate = isolate_next_;
        isolate_next_ = 0;
        closures_.push_back({it, visible_.size(), {}, may_change, {}, {}, isolate});
        std::vector<LoopCtx> outer_loops;
        outer_loops.swap(loops_);
        // Given to `isolate`, it can't use `unsafe`, so an `unsafe` around the call doesn't reach
        // inside it (CLX-535).
        int outer_unsafe = unsafe_depth_;
        bool outer_unsafe_used = unsafe_used_;
        unsafe_used_ = false;
        if (isolate == 1 || isolate == 4) unsafe_depth_ = 0;
        push_scope();
        for (Param& p : it->params) declare(p.local);
        // One that gives nothing back is a statement, as a function's body is, so it can end
        // with an `if` that has no `else`.
        Type* body = result && result->kind == TypeKind::unit ? check_expr_stmt(e->parts->body, false) : check(e->parts->body, result);
        pop_scope();
        if (unsafe_used_) {
            it->uses_unsafe = true;
            for (ClosureCtx& c : closures_) c.item->uses_unsafe = true;
        }
        unsafe_used_ = outer_unsafe_used || it->uses_unsafe;
        unsafe_depth_ = outer_unsafe;
        loops_.swap(outer_loops);
        std::vector<Local*> caps = std::move(closures_.back().captures);
        std::vector<Local*> changed = std::move(closures_.back().changed);
        it->capture_writes = ctx_.arena.copy(closures_.back().writes);
        closures_.pop_back();
        // Given to a plugin's call, it can't read a `Shared`, a `dyn`, an `Arena`, an `ArenaList`
        // or an end of a queue (CLX-74). A plain `fn(...)` that captures is refused below, which is
        // enough.
        if (isolate == 4 && !(fn_value && !caps.empty())) {
            std::unique_lock<std::recursive_mutex> lock(S_.type_inst_mu, std::defer_lock);
            if (S_.parallel) lock.lock();
            std::vector<const Item*> seen_cl;
            plugin_captures_ok(e->span, caps, seen_cl);
            it->plugin_checked = true;
        }
        it->changes = ctx_.arena.copy(changed);
        // A closure inside this one reads what it captures through this one's captures.
        for (Local* l : caps) note_capture(l);
        Type* r = result ? result : body;
        if (r->kind == TypeKind::never) r = T.unit;
        it->result_type = r;
        if (fn_value && !caps.empty()) {
            error(e->span, "this closure reads " + q(text(caps[0]->name)) + ", so it can't be a `fn(...)`, which holds "
                           "nothing; pass it straight to a parameter with a bound such as `Fn(i32) -> i32`, which can "
                           "read what it captures where it is");
        }
        it->captures = ctx_.arena.copy(caps);
        // Its value, given back: the body, or a statement of it for a closure that gives nothing.
        auto* st = ctx_.arena.make<Stmt>();
        st->span = e->parts->body->span;
        st->kind = r->kind == TypeKind::unit ? StmtKind::expr : StmtKind::return_;
        st->value = e->parts->body;
        auto* b = ctx_.arena.make<Block>();
        b->span = e->parts->body->span;
        std::vector<Stmt*> one{st};
        b->stmts = ctx_.arena.copy(one);
        it->body = b;
        if (S_.parallel) {
            std::string base = std::string(fn_ ? fn_->c_name : std::string_view("cx")) + "__closure";
            std::string chosen;
            for (;;) {
                std::uint32_t idx = ++fn_closure_count_;
                chosen = idx == 1 ? base : base + "_" + std::to_string(idx);
                if (!c_names_.count(chosen)) break;
            }
            it->c_name = ctx_.arena.copy(chosen);
            local_closures_moves_.push_back({it, !instance_mode_});
            if (fn_ && fn_->type_params.empty() && !(fn_->is_closure && fn_->result_type && fn_->result_type->open)) {
                local_closures_emit_.push_back(it);
            }
        } else {
            it->c_name = unique_c_name(std::string(fn_ ? fn_->c_name : std::string_view("cx")) + "__closure");
            closure_moves_.push_back({it, !instance_mode_});
            // A generic definition's closures are only checked; its instances' are what's emitted.
            if (fn_ && fn_->type_params.empty() && !(fn_->is_closure && fn_->result_type && fn_->result_type->open)) {
                closure_items_.push_back(it);
            }
        }
        return it;
    }

    // The arguments of a call that's wrong, checked for the names they use: a closure's
    // parameters take the error's type, so its body isn't reported again for them.
    void check_args(Expr* e) {
        for (Arg& a : e->args) {
            if (a.value->kind == ExprKind::closure && fn_) {
                closure_fn(a.value, std::vector<Type*>(a.value->parts->params.size(), T.error), nullptr, false, true);
            } else {
                check(a.value, nullptr);
            }
        }
    }

    // `Fn(i32) -> i32`, for the function type `call`.
    static std::string callable_text(const Type* call, bool mut = false) {
        std::string n(call->name);
        return (mut ? "FnMut" : "Fn") + n.substr(2);
    }

    // A closure's own type, for one passed to a parameter with an `Fn` bound.
    Type* closure_type(Item* it) {
        std::vector<Type*> params;
        std::vector<std::uint8_t> modes;
        for (const Param& p : it->params) {
            params.push_back(p.local->type);
            modes.push_back(static_cast<std::uint8_t>(ParamMode::read));
        }
        Type* call = T.fn_of(params, modes, it->result_type, false);
        auto [ln, col] = ctx_.sources.file(it->span.file).position(it->span.begin);
        (void)col;
        std::string name = "the closure on line " + std::to_string(ln);
        Type* t = T.closure_of(it, call, name);
        t->call_mut = !it->changes.empty();
        return t;
    }

    // `|x| ...` where a value goes: a plain `fn(...)` when that's what's wanted, or when its
    // parameters say their types, and it captures nothing. Passed to an `Fn` bound, it has a type
    // of its own, which `call_closure` gives it.
    Type* closure_value(Expr* e, Type* expected) {
        if (!fn_) {
            error(e->span, "a closure can only be written in a function");
            return T.error;
        }
        // Where an error left what's wanted unknown, its body is checked for the names it uses.
        if (expected && is_bad(expected)) {
            closure_fn(e, std::vector<Type*>(e->parts->params.size(), T.error), nullptr, false, true);
            return T.error;
        }
        if (expected && expected->kind == TypeKind::fn_) {
            if (expected->c_abi) {
                error(e->span, "a closure can't be " + a_type(expected) + ": C would call it with nothing it captures; "
                                   "pass an `@export_c` function, and what it needs through a pointer C hands back to it");
                return T.error;
            }
            if (expected->unsafe_fn) {
                error(e->span, "a closure isn't an `unsafe fn`");
                return T.error;
            }
            for (std::uint8_t m : expected->modes) {
                if (m != static_cast<std::uint8_t>(ParamMode::read)) {
                    error(e->span, "a closure's parameters are only read, so it can't be " + a_type(expected));
                    return T.error;
                }
            }
            if (expected->elem->is_result) {
                error(e->span, "a closure can't fail yet, so it can't be " + a_type(expected));
                return T.error;
            }
            std::vector<Type*> params(expected->elems.begin(), expected->elems.end());
            closure_fn(e, params, expected->elem, true);
            return expected;
        }
        std::vector<Type*> params;
        for (const Param& p : e->parts->params) {
            if (!p.type) {
                error(p.span, "can't tell what " + q(text(p.name)) + " is; give it a type, as in " +
                                  q("|" + std::string(text(p.name)) + ": i32| ...") +
                                  ", or pass the closure to a parameter that says");
                return T.error;
            }
            params.push_back(resolve_type(p.type));
            if (is_bad(params.back())) return T.error;
        }
        Item* it = closure_fn(e, params, nullptr, true);
        std::vector<Type*> ps;
        std::vector<std::uint8_t> modes;
        for (const Param& p : it->params) {
            ps.push_back(p.local->type);
            modes.push_back(static_cast<std::uint8_t>(ParamMode::read));
        }
        return T.fn_of(ps, modes, it->result_type, false);
    }

    // A closure passed to a parameter of generic type `f`, whose bound `Fn(A) -> R` says what its
    // parameters are, once the other arguments have said what the generic types in it are, and
    // whose result fills in the generic types in `R`. It gets a type of its own, which `f` takes.
    // After an argument's error, `quiet`, one it left unknown is checked with that error's type,
    // so its body's names count as used without a second error.
    Type* call_closure(Expr* e, Type* f, Subst& s, const Slice<Type*>& vars, bool quiet = false) {
        Type* sig = subst(f->call, s);
        std::vector<Type*> params;
        for (std::size_t i = 0; i < sig->elems.size(); i++) {
            Type* want = sig->elems[i];
            if (i < e->parts->params.size() && e->parts->params[i].type && unresolved(want, vars, s)) {
                Type* written = resolve_type(e->parts->params[i].type);
                if (is_bad(written)) return T.error;
                unify(sig->elems[i], written, s, vars);
                want = subst(want, s);
            }
            if (unresolved(want, vars, s) && quiet) {
                closure_fn(e, std::vector<Type*>(e->parts->params.size(), T.error), nullptr, false, true);
                return T.error;
            }
            if (unresolved(want, vars, s)) {
                std::string name = i < e->parts->params.size() ? std::string(text(e->parts->params[i].name)) : "x";
                error(i < e->parts->params.size() ? e->parts->params[i].span : e->span,
                      "can't tell what " + q(name) + " is yet; give it a type, as in " + q("|" + name + ": i32| ...") +
                          ", or the arguments before the closure that say");
                return T.error;
            }
            params.push_back(want);
        }
        Type* want_result = subst(sig->elem, s);
        bool infer_result = unresolved(want_result, vars, s);
        Item* it = closure_fn(e, params, infer_result ? nullptr : want_result, false, f->call_mut);
        if (is_bad(it->result_type) || e->parts->params.size() != params.size()) return T.error;
        if (infer_result && !unify(sig->elem, it->result_type, s, vars)) {
            error(e->parts->body->span, "this closure gives back " + a_type(it->result_type) + ", which doesn't fit " +
                                     q(callable_text(f->call, f->call_mut)));
            return T.error;
        }
        Type* t = closure_type(it);
        e->type = t;
        s[f] = t;
        return t;
    }

    // --- calls -------------------------------------------------------------------------------

    Type* call(Expr* e, Type* expected) {
        Expr* callee = e->callee;
        // `f(a) |x| { ... }`: a closure after the call is its last argument (CLX-98).
        if (e->parts->trailing) {
            std::vector<Arg> args(e->args.begin(), e->args.end());
            Arg a;
            a.value = e->parts->trailing;
            a.span = e->parts->trailing->span;
            args.push_back(a);
            e->args = ctx_.arena.copy(args);
            e->add(ctx_.arena).trailing = nullptr;
        }
        // `v.x(1)` with the cursor at `x`: what could be there is what could be without the call.
        if (S_.check_opt.completion && cursor_in_callee(callee)) {
            check(callee, nullptr);
            check_args(e);
            return T.error;
        }
        // `(s.f)(x)`: what's in parentheses is a value, so this calls a function value (D122).
        if (callee->parens) {
            Type* t = check(callee, nullptr);
            if (t->kind == TypeKind::fn_) return value_call(e, t);
            if (Type* call = callable(t)) return value_call(e, call);
            check_args(e);
            if (!is_bad(t)) error(callee->span, name_of(t) + " can't be called");
            return T.error;
        }
        if (callee->kind == ExprKind::name) {
            Name n = callee->path.parts[0];
            if (text(n) == "some" && !find_local(n)) return some_call(e, expected);
            if (n == n_List_ && !find_local(n)) return list_call(e, expected);
            if (n == n_Deque_ && !find_local(n)) return deque_call(e, expected);
            if (n == n_SlotMap_ && !find_local(n)) return slot_map_call(e, expected);
            if (n == n_Handle_ && !find_local(n)) {
                check_args(e);
                error(callee->span, "a `Handle` comes from its slot map's `insert`: `let h = m.insert(v)`");
                return T.error;
            }
            if (n == n_PriorityQueue_ && !find_local(n)) return heap_call(e, expected);
            if (n == n_Box_ && !find_local(n)) return box_call(e, expected, false);
            if (n == n_Shared_ && !find_local(n)) return box_call(e, expected, true);
            if (n == n_Arena_ && !find_local(n)) return arena_call(e);
            if (n == n_Receiver_ && !find_local(n)) return receiver_call(e, expected);
            if ((n == n_Sender_ || n == n_Thread_ || n == n_Library_) && !find_local(n)) {
                error(callee->span, n == n_Sender_   ? "a `Sender` comes from the `Receiver` of its queue: `r.sender()`"
                                    : n == n_Thread_ ? "a `Thread` is started with `Thread.spawn(task)`"
                                                     : "a `Library` is opened with `Library.open(path)`, in `unsafe`");
                check_args(e);
                return T.error;
            }
            if (n == n_ArenaList_ && !find_local(n)) {
                error(callee->span, "an `ArenaList` is made by an arena, in a `let` of its own: `var xs = a.list<i32>()`");
                check_args(e);
                return T.error;
            }
            if (is_table_name(n) && !find_local(n)) {
                return table_call(e, expected, is_map_name(n), table_kind(n));
            }
            if ((text(n) == "ok" || text(n) == "err") && !find_local(n)) {
                for (const Arg& a : e->args) check(a.value, nullptr);
                error(e->span, q(text(n)) + " only matches a result; a function that can fail gives back its value with "
                                            "`return` and its error with `fail`");
                return T.error;
            }
            Resolved r = resolve_name(n);
            switch (r.kind) {
                case NameKind::builtin: return builtin_call(e, r.builtin, expected);
                case NameKind::item:
                    if (r.item->kind != ItemKind::type_alias) {
                        if (r.item->kind != ItemKind::fn) {
                            error(callee->span, q(text(n)) + " isn't a function");
                            return T.error;
                        }
                        use_item(r.item);
                        return fn_call(e, r.item, nullptr, expected, Subst{}, callee->parts->type_args);
                    }
                    // `Tagged<i32>()`: a generic type alias builds what it names (CLX-436).
                    [[fallthrough]];
                case NameKind::type: {
                    Type* t = type_of_name(callee, r);
                    // A generic alias's arguments are its own, and what it names is built as if
                    // written without them. They're put back after, for a generic function's
                    // instances, which check a copy of this code again (CLX-436).
                    struct Restore {
                        Expr* callee;
                        Slice<TypeExpr*> args;
                        Arena& arena;
                        ~Restore() {
                            if (!args.empty()) callee->add(arena).type_args = args;
                        }
                    } restore{callee, callee->parts->type_args, ctx_.arena};
                    if (r.kind == NameKind::item && !restore.args.empty()) callee->add(ctx_.arena).type_args = {};
                    if (is_bad(t)) {
                        check_args(e);
                        return T.error;
                    }
                    callee->ref = Ref::type;
                    callee->named_type = t;
                    if (t->kind == TypeKind::struct_) return construct(e, t, expected);
                    if (t->kind == TypeKind::simd) return simd_construct(e, t);
                    if (t == T.string) return string_call(e);
                    // A type alias of a collection builds one as its own name does: `Names()`
                    // for `type Names = Map<String, i32>` is `Map<String, i32>()` (CLX-436).
                    if (callee->parts->type_args.empty()) {
                        if (t->kind == TypeKind::map || t->kind == TypeKind::set) {
                            return table_call(e, t, t->kind == TypeKind::map, t->table);
                        }
                        if (t->kind == TypeKind::deque) return deque_call(e, t);
                        if (t->kind == TypeKind::slot_map) return slot_map_call(e, t);
                        if (t->kind == TypeKind::list && !t->arena_list) {
                            if (t->shared || t->boxed) return box_call(e, t, t->shared);
                            return t->heap ? heap_call(e, t) : list_call(e, t);
                        }
                    }
                    if (t->kind == TypeKind::enum_) {
                        error(callee->span, "build " + a_type(t) + " from one of its variants, such as " + q(variant_text(t, 0)));
                        check_args(e);
                        return T.error;
                    }
                    if (t->kind == TypeKind::param) {
                        error(callee->span, q(t->name) + " is a generic parameter, so there's nothing to build or convert to");
                        check_args(e);
                        return T.error;
                    }
                    return conversion(e, t, Conv::exact);
                }
                case NameKind::local: {
                    Type* t = check(callee, nullptr);
                    if (t->kind == TypeKind::fn_) return value_call(e, t);
            if (Type* call = callable(t)) return value_call(e, call);
                    check_args(e);
                    if (!is_bad(t)) error(callee->span, q(text(n)) + " is " + a_type(t) + ", not a function");
                    return T.error;
                }
                case NameKind::none:
                    if (!failed_import(n) && !module_item_error(callee->span, n) &&
                        !module_name_error(callee->span, n, "a function")) {
                        error(callee->span, "unknown function " + q(text(n)));
                    }
                    check_args(e);
                    return T.error;
            }
        }
        if (callee->kind == ExprKind::optional_field) return optional_call(e, expected);
        if (callee->kind == ExprKind::field && !callee->is_tuple_index && callee->lhs->kind == ExprKind::name &&
            callee->lhs->path.parts.size() == 1 && callee->lhs->path.parts[0] == n_Thread_ && !find_local(n_Thread_) &&
            !env_type(n_Thread_)) {
            return thread_static(e);
        }
        if (callee->kind == ExprKind::field && !callee->is_tuple_index && callee->lhs->kind == ExprKind::name &&
            callee->lhs->path.parts.size() == 1 && callee->lhs->path.parts[0] == n_Library_ && !find_local(n_Library_) &&
            !env_type(n_Library_)) {
            return library_static(e);
        }
        if (callee->kind == ExprKind::field && !callee->is_tuple_index) {
            // Single `resolve_name` for interface calls (`I.m(...)`) and static/type calls (`T.m(...)`).
            if (callee->lhs->kind == ExprKind::name) {
                Resolved r = resolve_name(callee->lhs->path.parts[0]);
                if (!e->parts->only_interface && r.kind == NameKind::item && r.item->kind == ItemKind::interface) {
                    return interface_call(e, r.item);
                }
                if (names_a_type(r)) {
                    Type* t = type_of_name(callee->lhs, r);
                    if (is_bad(t)) {
                        check_args(e);
                        return T.error;
                    }
                    callee->lhs->ref = Ref::type;
                    callee->lhs->named_type = t;
                    return static_call(e, t, expected);
                }
            }
            // `f().context(text)` takes the result of a call that can fail (CLX-95).
            bool context = callee->member == n_context_ && error_item_ && callee->parts->type_args.empty() && !e->parts->only_interface;
            Type* recv = context ? handled(callee->lhs) : check(callee->lhs, nullptr);
            if (context && recv->is_result) return context_call(e, recv);
            if (is_bad(recv)) {
                check_args(e);
                return T.error;
            }
            if (recv->kind == TypeKind::arena) return arena_method(e, recv, expected);
            if ((recv->kind == TypeKind::sender || recv->kind == TypeKind::receiver || recv->kind == TypeKind::thread) &&
                callee->member != n_copy_) {
                return handle_method(e, recv);
            }
            if (recv->kind == TypeKind::library && callee->member != n_copy_) return library_method(e, expected);
            if (recv->kind == TypeKind::dyn && callee->member != n_copy_) return dyn_call(e, recv, expected);
            // `p.cast<T>()` and `p.to_fn<F>()` (CLX-332, CLX-333).
            if (recv->kind == TypeKind::pointer && callee->member != n_copy_) return pointer_method(e, recv);
            if (recv->kind == TypeKind::fn_ && recv->c_abi && text(callee->member) == "addr" && !e->parts->only_interface) {
                if (unsafe_depth_ == 0) {
                    error(callee->span, "taking a C function's address needs `unsafe`; write `unsafe { f.addr() }`");
                    check_args(e);
                    return T.error;
                }
                unsafe_used_ = true;
                return pointer_method(e, recv);
            }
            // `addr.to_ptr<T>()` and `addr.to_fn<F>()` (CLX-389). A method of the program's own of
            // that name, from an interface the number implements, comes first.
            if (is_int(recv) && (text(callee->member) == "to_ptr" || text(callee->member) == "to_fn") && !e->parts->only_interface &&
                !lookup(recv, callee->member).fn) {
                return address_method(e, recv);
            }
            if (recv->kind == TypeKind::simd && text(callee->member) == "bitcast" && !e->parts->only_interface) {
                return simd_method(e, recv);
            }
            if (!callee->parts->type_args.empty() && !lookup(recv, callee->member, e->parts->only_interface).fn) {
                error(callee->parts->type_args[0]->span, q(text(callee->member)) + " doesn't take generic arguments");
                check_args(e);
                return T.error;
            }
            if (callee->member == n_copy_ && !e->parts->only_interface) return copy_call(e, recv);
            if (callee->member == n_cmp_ && !e->parts->only_interface) return cmp_call(e, recv);
            if (callee->member == n_java_hash_ && !e->parts->only_interface) return java_hash_call(e, recv);
            if (callee->member == n_add_ && recv == hasher_type_ && !e->parts->only_interface) return hash_add(e);
            Member mem = lookup(recv, callee->member, e->parts->only_interface);
            // Through a parameter, the bound says which interface answers, and an instance, whose
            // type could have the name in another interface too, keeps to it.
            if (recv->kind == TypeKind::param && mem.fn && !mem.ambiguous) e->add(ctx_.arena).only_interface = mem.iface;
            if (mem.ambiguous) {
                error(callee->span, q(text(callee->member)) + " is in more than one interface " + name_of(recv) +
                                        " implements; say which, as in " + q(ambiguity_example(recv, callee->member)));
                check_args(e);
                return T.error;
            }
            if (!mem.fn && e->parts->only_interface) {
                error(callee->lhs->span, name_of(recv) + " doesn't implement " + q(iface_text(e->parts->only_interface)));
                check_args(e);
                return T.error;
            }
            if (mem.fn && (prop_of(mem.iface) >= 0 || operator_of(mem.iface) >= 0 || (indexing(mem.iface) && !e->from_index))) {
                error(callee->span, called_by_name(mem.iface));
                check_args(e);
                return T.error;
            }
            if (mem.fn) {
                if (!member_visible(mem)) private_member(callee->span, mem.fn);
                if (!mem.fn->is_method) {
                    error(callee->span, q(text(mem.fn->name)) + " isn't a method; call it as " +
                                            q(std::string(recv->name) + "." + std::string(text(mem.fn->name)) + "(...)"));
                    check_args(e);
                    return T.error;
                }
                use_item(mem.fn);
                return fn_call(e, mem.fn, callee->lhs, expected, std::move(mem.s), callee->parts->type_args);
            }
            if (recv->kind == TypeKind::param) {
                error(callee->span, name_of(recv) + " has no method " + q(text(callee->member)) +
                                        (recv->bounds.empty() ? "; give it a bound that has one, such as " + q("<" + std::string(recv->name) + ": Shape>")
                                                              : std::string("")));
                check_args(e);
                return T.error;
            }
            if (recv->kind == TypeKind::struct_ || recv->kind == TypeKind::enum_) {
                Item* m = nullptr;
                if (!m) {
                    if (recv->kind == TypeKind::enum_) {
                        error(callee->span, name_of(recv) + " has no method " + q(text(callee->member)));
                        return T.error;
                    }
                    ensure_filled(recv);
                    for (const FieldDecl& f : recv->item->fields) {
                        if (f.name == callee->member) {
                            bool fn = f.resolved && f.resolved->kind == TypeKind::fn_;
                            error(callee->span, q(text(f.name)) + " is a field of " + name_of(recv) + ", not a method" +
                                                    (fn ? "; call the function it holds with " +
                                                              q("(" + place_text(callee) + ")(...)")
                                                        : std::string()));
                            check_args(e);
                            return T.error;
                        }
                    }
                    error(callee->span, name_of(recv) + " has no method " + q(text(callee->member)));
                    return T.error;
                }
            }
            if (recv->kind == TypeKind::string || recv->kind == TypeKind::str || recv->kind == TypeKind::list ||
                recv->kind == TypeKind::deque || recv->kind == TypeKind::map || recv->kind == TypeKind::set ||
                recv->kind == TypeKind::optional || recv->kind == TypeKind::array || recv->kind == TypeKind::slot_map ||
                recv->kind == TypeKind::handle) {
                return builtin_method(e, recv);
            }
            if (recv->kind == TypeKind::pointer) return pointer_method(e, recv);
            if (recv->kind == TypeKind::simd) return simd_method(e, recv);
            return prim_method(e, recv);
        }
        Type* t = check(callee, nullptr);
        if (t->kind == TypeKind::fn_) return value_call(e, t);
            if (Type* call = callable(t)) return value_call(e, call);
        check_args(e);
        if (!is_bad(t)) error(callee->span, "this can't be called");
        return T.error;
    }

    // `Shape.area(x)`: the method `area` of `Shape`, on `x`, for when two interfaces have the
    // name. It's rewritten as `x.area()` that looks only in `Shape`.
    Type* interface_call(Expr* e, Item* iface) {
        Expr* callee = e->callee;
        use_item(iface);
        if (prop_of(iface) >= 0 || operator_of(iface) >= 0 || indexing(iface)) {
            error(callee->span, called_by_name(iface));
            check_args(e);
            return T.error;
        }
        Item* member = interface_member(iface, callee->member);
        if (!member || member->kind != ItemKind::fn) {
            error(callee->span, q(text(iface->name)) + " has no function " + q(text(callee->member)));
            check_args(e);
            return T.error;
        }
        if (!member->is_method) {
            error(callee->span, "call " + q(text(member->name)) + " on a type that implements " + q(text(iface->name)) +
                                    ", as in " + q("T." + std::string(text(member->name)) + "(...)"));
            check_args(e);
            return T.error;
        }
        if (e->args.empty() || e->args[0].name) {
            error(e->span, q(std::string(text(iface->name)) + "." + std::string(text(member->name))) +
                               " takes the value to call it on first");
            check_args(e);
            return T.error;
        }
        Expr* recv = e->args[0].value;
        Expr* f = ctx_.arena.make<Expr>(*callee, ctx_.arena);
        f->lhs = recv;
        f->span = callee->span;
        std::vector<Arg> rest(e->args.begin() + 1, e->args.end());
        e->callee = f;
        e->args = ctx_.arena.copy(rest);
        e->add(ctx_.arena).only_interface = iface;
        return call(e, nullptr);
    }

    // A derived property's function is called by what it's behind, so there's one way to compare,
    // show or hash a value whether its type writes its own or not.
    std::string called_by_name(const Item* iface) {
        if (iface && iface_root(iface) == index_iface_) return "`index` is what `a[k]` calls; write `a[k]`";
        if (iface && iface_root(iface) == set_index_iface_) return "`set_index` is what `a[k] = v` calls; write `a[k] = v`";
        if (int k = operator_of(iface); k >= 0) {
            static const char* const use[kOperators] = {"a + b", "a - b", "a * b", "a / b", "a % b", "-a"};
            static const char* const sign[kOperators] = {"+", "-", "*", "/", "%", "-a"};
            return q(text(n_op_fn_[k])) + " is what " + q(sign[k]) + " calls; write " + q(use[k]);
        }
        switch (prop_of(iface)) {
            case p_equal: return "`eq` is what `==` calls; compare with `a == b`";
            case p_display: return "`show` is what `{x}` calls; show a value with `print(\"{x}\")`";
            case p_hash: return "`hash` is what maps and sets call; inside a `hash`, add a value with `h.add(x)`";
            case p_java_hash: return "call `java_hash` on a value: `x.java_hash()`";
            default: return "call `cmp` on a value: `a.cmp(b)`";
        }
    }

    // `h.add(x)`: folds a value into the hash a hand-written `hash` makes (D102).
    Type* hash_add(Expr* e) {
        e->call = CallKind::builtin_method;
        e->bmethod = BMethod::hash_add;
        if (e->args.size() != 1) {
            error(e->span, "`add` takes one argument, the value to add to the hash");
            check_args(e);
            return T.error;
        }
        Arg& a = e->args[0];
        if (a.name || a.is_mut) error(a.span, "this argument can't be named or `mut`");
        Type* at = check(a.value, nullptr);
        if (is_bad(at)) return T.error;
        if (!hashable(at)) {
            error(a.value->span, "values of type " + name_of(at) + " can't be hashed" + lacking(at, p_hash));
            return T.error;
        }
        Expr* lhs = e->callee->lhs;
        if (Local* root = place_root(lhs)) require_writable(lhs, root, false);
        else error(lhs->span, "`add` changes the `Hasher`, so call it on a variable");
        return T.unit;
    }

    std::string ambiguity_example(Type* t, Name member) {
        for (Item* b : t->bounds) {
            if (interface_member(b, member)) return std::string(text(b->name)) + "." + std::string(text(member)) + "(x)";
        }
        auto found = impls_by_head_.find(head(t));
        if (found != impls_by_head_.end()) {
            for (ImplInfo* info : found->second) {
                if (info->iface && interface_member(info->iface, member)) {
                    return std::string(text(info->iface->name)) + "." + std::string(text(member)) + "(x)";
                }
            }
        }
        return "Interface." + std::string(text(member)) + "(x)";
    }

    Type* static_call(Expr* e, Type* t, Type* expected) {
        std::string_view m = text(e->callee->member);
        if (t->kind == TypeKind::simd) return simd_static(e, t);
        if (is_numeric(t) || t->kind == TypeKind::char_ || t->kind == TypeKind::rune) {
            if (m == "wrap") return conversion(e, t, Conv::wrap);
            if (m == "saturate") return conversion(e, t, Conv::saturate);
            if (m == "nearest") return conversion(e, t, Conv::nearest);
            if (m == "round") return conversion(e, t, Conv::round);
            if (m == "try_from") return try_from(e, t);
            if (m == "parse" && is_numeric(t)) return static_builtin(e, t, PrimMethod::parse, nullptr, T.optional_of(t));
            if (m == "parse_radix" && is_int(t)) return parse_radix(e, t);
            if (m == "div_wide" && is_int(t) && !t->is_signed && !t->is_usize) return div_wide(e, t);
            if (m == "from_bits" && is_float(t)) {
                return static_builtin(e, t, PrimMethod::from_bits, t->bits == 32 ? T.u32 : T.u64, t);
            }
        }
        if (t == T.string && m == "from_utf8") {
            return static_builtin(e, t, PrimMethod::from_utf8, T.list_of(T.u8), T.optional_of(T.string));
        }
        if (t->kind == TypeKind::enum_) {
            std::uint32_t i = find_variant(t, e->callee->member);
            if (i != UINT32_MAX) return variant_call(e, t, i, expected);
            if (m == "try_from") return try_from(e, t);
        }
        Member mem = lookup(t, e->callee->member, e->parts->only_interface);
        if (t->kind == TypeKind::param && mem.fn && !mem.ambiguous) e->add(ctx_.arena).only_interface = mem.iface;
        if (mem.ambiguous) {
            error(e->callee->span, q(m) + " is in more than one " + (is_identity(t) ? "impl of " : "interface ") + name_of(t) +
                                       (is_identity(t) ? "; give its types, as in " + q(std::string(text(t->generic->name)) + "<...>." + std::string(m) + "(...)")
                                                       : std::string(" implements")));
            check_args(e);
            return T.error;
        }
        if (mem.fn) {
            if (!member_visible(mem)) private_member(e->callee->span, mem.fn);
            if (mem.fn->is_method) {
                error(e->callee->span, q(text(mem.fn->name)) + " is a method; call it on a value: " + q("x." + std::string(m) + "(...)"));
                check_args(e);
                return T.error;
            }
            use_item(mem.fn);
            return fn_call(e, mem.fn, nullptr, expected, std::move(mem.s), e->callee->parts->type_args);
        }
        error(e->callee->span, name_of(t) + " has no function " + q(m));
        check_args(e);
        return T.error;
    }

    Type* variant_call(Expr* e, Type* t, std::uint32_t i, Type* expected) {
        ensure_filled(t);
        use_item(t->item->origin ? t->item->origin : t->item);
        const VariantDecl& v = t->item->variants[i];
        e->call = CallKind::variant;
        e->field_index = i;
        if (v.types.empty()) {
            error(e->span, q(variant_text(t, i)) + " holds no data; write it without parentheses");
            check_args(e);
            return T.error;
        }
        if (v.has_fields) {
            error(e->span, q(variant_text(t, i)) + " has named fields; write " + q(variant_text(t, i) + " { ... }"));
            check_args(e);
            return T.error;
        }
        if (e->args.size() != v.types.size()) {
            error(e->span, q(variant_text(t, i)) + " holds " + std::to_string(v.types.size()) +
                               (v.types.size() == 1 ? " value" : " values") + ", but " +
                               std::to_string(e->args.size()) + " were given");
            check_args(e);
            return T.error;
        }
        // `Either.Left(1)`: a generic enum's types come from the values, or from where it goes.
        bool infer = is_identity(t);
        Subst sub;
        Slice<Type*> vars = infer ? t->item->type_params : Slice<Type*>{};
        if (infer && expected && expected->generic == t->generic) unify(t, expected, sub, vars);
        std::vector<Expr*> ordered;
        for (std::size_t k = 0; k < e->args.size(); k++) {
            Arg& a = e->args[k];
            if (a.name || a.is_mut) error(a.span, "a variant's values can't be named or `mut`");
            check_inferred(a.value, v.types[k], sub, vars);
            ordered.push_back(a.value);
        }
        e->ordered_args = ctx_.arena.copy(ordered);
        if (infer) {
            return inferred_instance(t->generic, sub, e->callee->span,
                                     std::string(text(t->generic->name)) + "<...>." + std::string(text(v.name)) + "(...)");
        }
        return t;
    }

    // `T.try_from(x)`: `x` as a `T`, or `none` if it doesn't fit.
    Type* try_from(Expr* e, Type* to) {
        Expr* a = single_arg(e, "`try_from`");
        if (!a) return T.error;
        e->call = CallKind::try_from;
        e->named_type = to;
        Type* from = check(a, to->kind == TypeKind::enum_ ? to->repr : nullptr);
        if (is_bad(from)) return T.error;
        if (to->kind == TypeKind::enum_) {
            use_item(to->item);
            if (to->has_data || !to->item->repr) {
                error(e->span, name_of(to) + " has no representation to convert from; give it one, such as " +
                                   q("enum " + std::string(to->name) + ": u8"));
                return T.error;
            }
            return T.optional_of(to);
        }
        if (!is_integral(from) || !is_integral(to)) {
            error(e->span, "`try_from` converts between integer types" +
                               std::string(is_float(from) ? "; for a float, Java's cast is `saturate`" : ""));
            return T.error;
        }
        if (from == to) {
            error(e->span, "this is already " + a_type(to) + "; remove the conversion");
            return T.error;
        }
        if (exact_conversion(from, to)) {
            error(e->span, name_of(from) + " always fits in " + name_of(to) + "; write " + q(std::string(to->name) + "(...)"));
            return T.error;
        }
        return T.optional_of(to);
    }

    // Checks a call's arguments against `f`'s parameters, matching names, and records them in
    // parameter order. `receiver` is the value a method is called on.
    Type* fn_call(Expr* e, Item* f, Expr* receiver, Type* expected = nullptr, Subst s = {},
                  Slice<TypeExpr*> type_args = {}) {
        check_signature(f);
        // Through a `dyn`, `Self` is no type in particular, so there's no instance to make.
        bool through_dyn = dyn_self_;
        dyn_self_ = false;
        e->call = receiver ? CallKind::method : CallKind::fn;
        e->item = f;
        // CLX-332: a `@handle` struct's `drop` runs once, when the value is dropped.
        if (f->impl_type && f->impl_type->kind == TypeKind::struct_ && f->impl_type->item && drop_of(f->impl_type) == f) {
            error(e->callee->span, "`drop` runs by itself when " + a_type(f->impl_type) + " is dropped, so it isn't called; to "
                                   "drop one now, pass it to a function that takes it with `own`");
        }
        if (f->is_extern) {
            if (unsafe_depth_ == 0) {
                error(e->callee->span, q(text(f->name)) + " is a C function, so calling it needs `unsafe`");
            }
            unsafe_used_ = true;
        }
        if (f->is_unsafe) {
            if (unsafe_depth_ == 0) {
                error(e->callee->span, q(text(f->name)) + " is an `unsafe` function, so calling it needs `unsafe`");
            }
            unsafe_used_ = true;
        }
        // A generic function's types come from `f<...>`, then the receiver, the arguments in the
        // order they're written, and where the result goes.
        const Slice<Type*>& vars = f->type_params;
        bool generic = !vars.empty();
        // `f<...>` gives the types, and the lengths too or else the arrays do. After too many or
        // too few, the call is still checked, for what else is wrong with it.
        if (!type_args.empty() && bind_written(f, text(f->name), type_args, s) == Written::bad) return T.error;
        if (generic && receiver && !f->params.empty() && f->params[0].local) {
            unify(f->params[0].local->type, receiver->type, s, vars);
        }
        // Under `try`, what's expected of the `try` is expected of the call's value (CLX-269).
        Type* want = expected;
        Type* result_type = f->result_type;
        if (!want && e == try_call_ && result_type && result_type->is_result) {
            want = try_expected_;
            result_type = ok_type(result_type);
        }
        if (generic && want && !is_bad(want) && result_type && mentions_any(result_type, vars)) {
            Subst trial = s;
            if (unify(result_type, want, trial, vars)) s = std::move(trial);
        }
        std::size_t first = receiver ? 1 : 0;
        std::size_t n = f->params.size();
        std::vector<Expr*> ordered(n, nullptr);
        std::vector<bool> is_mut(n, false);
        if (receiver) {
            ordered[0] = receiver;
            const Param& p = f->params[0];
            if (p.mode == ParamMode::mut) {
                Local* root = place_root(receiver);
                if (!root) error(receiver->span, q(text(f->name)) + " changes its receiver, so it must be called on a variable");
                else require_writable(receiver, root, false);
                is_mut[0] = true;
            }
        }
        bool named_seen = false;
        std::size_t next = first;
        bool ok = true;
        bool bad_arg = false;
        std::vector<std::pair<Expr*, Type*>> later;
        for (Arg& a : e->args) {
            std::size_t index;
            if (a.name) {
                named_seen = true;
                index = n;
                for (std::size_t i = first; i < n; i++) {
                    if (f->params[i].name == a.name) index = i;
                }
                if (index == n) {
                    error(a.span, q(text(f->name)) + " has no parameter " + q(text(a.name)));
                    check(a.value, nullptr);
                    ok = false;
                    continue;
                }
            } else {
                if (named_seen) {
                    error(a.span, "unnamed arguments must come before named ones");
                    check(a.value, nullptr);
                    ok = false;
                    continue;
                }
                index = next++;
                if (index >= n) {
                    std::size_t least = n;
                    while (least > first && f->params[least - 1].default_value) least--;
                    std::string count = least == n ? std::to_string(n - first) : std::to_string(least - first) + " to " + std::to_string(n - first);
                    error(a.span, q(text(f->name)) + " takes " + count + " argument" + (least == n && n - first == 1 ? "" : "s") +
                                      ", but more were given");
                    check(a.value, nullptr);
                    ok = false;
                    continue;
                }
            }
            if (ordered[index]) {
                error(a.span, "parameter " + q(text(f->params[index].name)) + " is given twice");
                check(a.value, nullptr);
                ok = false;
                continue;
            }
            const Param& p = f->params[index];
            Type* want = p.local ? p.local->type : T.error;
            if (f->isolate == 2 && index == 1 && a.value->kind == ExprKind::closure) {
                // CLX-535: what `isolate_owned` runs owns its input, and a closure's parameters
                // are only read.
                error(a.value->span, "`isolate_owned` gives its input to a function that takes it with `own`, as "
                                     "`fn parse(bytes: own List<u8>) -> Packet` does, and a closure's parameters are only "
                                     "read; pass a function, or give a closure that only reads to `isolate`");
                if (fn_) closure_fn(a.value, std::vector<Type*>(a.value->parts->params.size(), T.error), nullptr, false, true);
                ordered[index] = a.value;
                ok = false;
                continue;
            }
            // An untyped literal, such as `1` or `none`, waits until the other arguments have said
            // what the parameters are, so `pick(c, 1, 2i64)` picks between `i64`s.
            if (generic && is_untyped_literal(a.value) && unresolved(subst(want, s), vars, s)) {
                later.push_back({a.value, want});
            } else if (generic && a.value->kind == ExprKind::closure && want->kind == TypeKind::param && want->call &&
                       std::find(vars.begin(), vars.end(), want) != vars.end()) {
                // It reads what it captures where it is, so nothing can keep it (CLX-98).
                if (p.mode == ParamMode::own) {
                    error(a.value->span, q(text(f->name)) + " takes " + q(text(p.name)) + " as `own`, to keep, and a closure "
                                         "reads what it captures where it is, so it can only be passed to a parameter that "
                                         "isn't `own`");
                    bad_arg = true;
                }
                later.push_back({a.value, want});
            } else {
                Expr* saved_view = str_view_ok_;
                if (p.mode == ParamMode::read && want == T.string) str_view_ok_ = a.value;
                if (!generic && p.type) expect_written(a.value, p.type);
                // A closure given as `Instance.read`'s `fn(S, I) -> O` is a plugin's call too (CLX-625).
                if (f->plugin_entry && a.value->kind == ExprKind::closure) isolate_next_ = 4;
                Type* got = generic ? check_inferred(a.value, want, s, vars) : check(a.value, want);
                isolate_next_ = 0;
                str_view_ok_ = saved_view;
                if (is_bad(got)) bad_arg = true;
            }
            if (p.mode == ParamMode::mut && a.value->parts->to_dyn) {
                mut_dyn(a.value);
            } else if (p.mode == ParamMode::mut) {
                if (!a.is_mut) {
                    error(a.value->span, q(text(f->name)) + " can change " + q(text(p.name)) + ", so pass it as " +
                                             q("mut ...") + " to show that");
                    if (Local* root = place_root(a.value)) root->used = root->mutated = true;  // one error is enough
                } else if (Local* root = place_root(a.value)) {
                    require_writable(a.value, root, false);
                } else {
                    error(a.value->span, "only a variable can be passed as `mut`");
                }
                is_mut[index] = true;
            } else if (a.is_mut) {
                error(a.span, q(text(f->name)) + " doesn't change " + q(text(p.name)) + "; remove `mut`");
            }
            ordered[index] = a.value;
        }
        for (auto& [v, want] : later) {
            if (v->kind == ExprKind::closure) {
                // Given to `isolate`, it's checked for what it may do there (CLX-535).
                if (f->isolate == 1 || f->isolate == 3) isolate_next_ = f->isolate;
                if (f->plugin_entry) isolate_next_ = 4;
                if (is_bad(call_closure(v, want, s, vars, bad_arg))) bad_arg = true;
                isolate_next_ = 0;
                continue;
            }
            // A second `none` that still can't tell its type would only repeat the first's error.
            if (bad_arg && v->kind == ExprKind::none_lit && unresolved(subst(want, s), vars, s)) continue;
            if (in_interface(f) && want->kind == TypeKind::param && unresolved(subst(want, s), vars, s)) {
                if (Type* only = literal_impl(f, want, v, s)) s[want] = only;
            }
            if (is_bad(check_inferred(v, want, s, vars))) bad_arg = true;
        }
        // What a function or a closure passed for an `Fn` bound gives back says what the generic
        // types in the bound's result are.
        for (Type* p : vars) {
            if (!p->call) continue;
            auto it = s.find(p);
            if (it == s.end()) continue;
            if (Type* got = it->second->kind == TypeKind::fn_ ? it->second : callable(it->second)) unify(p->call, got, s, vars);
        }
        for (std::size_t i = first; i < n; i++) {
            if (!ordered[i] && f->params[i].default_value) ordered[i] = f->params[i].default_value;  // CLX-111
        }
        for (std::size_t i = first; i < n && ok; i++) {
            if (!ordered[i]) error(e->span, "missing argument " + q(text(f->params[i].name)) + " for " + q(text(f->name)));
        }
        // `a[k] = v` and `a[k] += v`: the value is worked out before the call, and moved into it,
        // so it can read `a` (CLX-72).
        if (e->from_index && ordered.size() == 3) {
            std::vector<Expr*> but_value = ordered;
            but_value[2] = nullptr;
            distinct_muts(but_value, is_mut);
        } else {
            distinct_muts(ordered, is_mut);
        }
        changed_captures(ordered);
        e->ordered_args = ctx_.arena.copy(ordered);
        Type* result = f->result_type ? f->result_type : T.error;
        if (!generic) return result;
        std::vector<Type*> args;
        for (Type* p : vars) {
            auto it = s.find(p);
            if (it == s.end()) {
                if (ok && !bad_arg && p->length_param) {
                    // A length comes from an array's type, not from `f<...>` (CLX-323).
                    error(e->callee->span, "can't tell what " + q(p->name) + " is in this call to " + q(text(f->name)) +
                                               "; it's the length of an array the call is given or gives back, so give the "
                                               "variable it goes in an array type");
                } else if (ok && !bad_arg) {
                    error(e->callee->span, "can't tell what " + q(p->name) + " is in this call to " + q(text(f->name)) +
                                               (f->generics.empty() ? std::string("")
                                                                    : "; give it, as in " + q(std::string(text(f->name)) + "<...>(...)")));
                }
                return T.error;
            }
            args.push_back(it->second);
        }
        if (!ok) return T.error;
        if (through_dyn) return subst(result, s);
        if (!check_bounds(vars, args, e->span, q(text(f->name)))) return T.error;
        result = subst(result, s);
        bool open = false;
        for (Type* a : args) open = open || a->open;
        // Inside a generic definition the call is only checked; its instance comes with the caller's.
        if (!open) {
            if (f->plugin_entry && !plugin_types_ok(f, args, e->span)) return T.error;
            Item* inst = in_interface(f) ? impl_fn(f, args, e->span) : instance_fn(f, args, e->span);
            if (!inst) return T.error;
            e->item = inst;
        }
        return result;
    }

    // A call of a generic interface's function, where the impls chose (D103), with an untyped
    // literal `v` for the interface's parameter `p`: the type of the one impl for `Self` that the
    // literal can be, or null. So `n + 1` takes `Add<i64>` when that's the integer impl, and
    // `m.scale(2)` takes `Scale<i64>` when that's the one (CLX-143).
    Type* literal_impl(Item* f, Type* p, const Expr* v, const Subst& s) {
        Item* g = f->interface_item;
        auto self = s.find(g->type_params[0]);
        if (self == s.end() || self->second->open) return nullptr;
        std::size_t k = 1;
        while (k < g->type_params.size() && g->type_params[k] != p) k++;
        if (k == g->type_params.size()) return nullptr;
        auto found = impls_by_head_.find(head(self->second));
        if (found == impls_by_head_.end()) return nullptr;
        Type* only = nullptr;
        for (ImplInfo* info : found->second) {
            if (!info->iface || iface_root(info->iface) != g || info->iface->type_args.size() < k) continue;
            Subst u;
            if (!unify(info->self, self->second, u, info->impl->type_params)) continue;
            Type* a = info->iface->type_args[k - 1];
            if (a->open || !literal_can_be(v, a)) continue;
            if (only && only != a) return nullptr;
            only = a;
        }
        return only;
    }

    // Whether an untyped literal can have type `t`.
    bool literal_can_be(const Expr* v, const Type* t) const {
        if (v->kind == ExprKind::unary && v->op == Op::neg) return (is_float(t) || t->is_signed) && literal_can_be(v->lhs, t);
        switch (v->kind) {
            case ExprKind::int_lit: return is_int(t);
            case ExprKind::float_lit: return is_float(t);
            case ExprKind::char_lit: return t->kind == TypeKind::char_ || t->kind == TypeKind::rune;
            case ExprKind::none_lit: return t->kind == TypeKind::optional;
            default:
                if (is_some_call(v)) return t->kind == TypeKind::optional && literal_can_be(v->args[0].value, t->elem);
                return false;
        }
    }

    // Whether `f` is declared in an interface, rather than in an impl.
    static bool in_interface(const Item* f) {
        return f->interface_item && !f->interface_item->origin && f->impl_type == f->interface_item->type_params[0];
    }

    // An interface's function for real types, `Self` and then the interface's own parameters: the
    // impl's, or the interface's default when the impl doesn't replace it. A call reaches here with
    // the interface's function when the arguments chose between impls (D103).
    Item* impl_fn(Item* f, const std::vector<Type*>& args, Span site) {
        Item* g = f->interface_item;
        Item* want = iface_instance(g, std::vector<Type*>(args.begin() + 1, args.begin() + g->type_params.size()));
        if (auto found = impls_by_head_.find(head(args[0])); found != impls_by_head_.end()) {
            for (ImplInfo* info : found->second) {
                Subst s;
                if (!impl_matches(info, args[0], want, s) || !bounds_hold(info->impl->type_params, s)) continue;
                mark_used(info->used);
                auto m = info->members.find(f->name);
                if (m == info->members.end()) break;
                Item* x = m->second;
                if (x->type_params.empty()) return x;
                // The impl's parameters, from its type, then the function's own, from the call.
                std::size_t own = x->generics.size(), first = x->type_params.size() - own;
                std::vector<Type*> xs;
                for (std::size_t i = 0; i < first; i++) {
                    Type* p = x->type_params[i];
                    xs.push_back(s.count(p) ? s.at(p) : T.error);
                }
                for (std::size_t k = 0; k < own; k++) {
                    std::size_t at = g->type_params.size() + k;
                    xs.push_back(at < args.size() ? args[at] : T.error);
                }
                return instance_fn(x, xs, site);
            }
        }
        return f->body ? instance_fn(f, args, site) : nullptr;
    }

    // What makes an `Error` of an error of type `from`, its text, where `try` or `fail` passes it to
    // a function that fails with `Error` (CLX-95). Null, with the reason, if it can't be shown.
    Item* to_error(Type* from, Span site) {
        if (!printable(from)) {
            error(site, "this error is " + a_type(from) + ", which can't become an `Error`, since `Error` holds an error's " +
                            "text and " + name_of(from) + " can't be shown in a string" + lacking(from, p_display));
            return nullptr;
        }
        if (from->open) return error_from_fn_;
        return instance_fn(error_from_fn_, {from}, site);
    }

    // `f().context(text)`: `f`'s result with its error made an `Error`, and `text`, what was being
    // done, added to it (CLX-95). `text` is worked out only if `f` fails.
    Type* context_call(Expr* e, Type* recv) {
        e->call = CallKind::context;
        Type* et = error_type();
        if (e->args.size() != 1 || e->args[0].name) {
            error(e->span, "`.context` takes one argument, the text that says what was being done, as in "
                           "`try read_text(path).context(\"reading {path}\")`");
            check_args(e);
            return T.error;
        }
        Type* text_t = check(e->args[0].value, T.string);
        Type* from = err_type(recv);
        e->ordered_args = ctx_.arena.copy(std::vector<Expr*>{e->callee->lhs, e->args[0].value});
        if (is_bad(from) || is_bad(text_t)) return T.error;
        if (from == et) {
            e->item = error_add_fn_;
        } else if (!printable(from)) {
            error(e->callee->lhs->span, "this call fails with " + a_type(from) + ", which can't become an `Error`, since `Error` " +
                                            "holds an error's text and " + name_of(from) + " can't be shown in a string" +
                                            lacking(from, p_display));
            return T.error;
        } else {
            e->item = from->open ? error_context_fn_ : instance_fn(error_context_fn_, {from}, e->span);
            if (!e->item) return T.error;
        }
        return result_of(ok_type(recv), et);
    }

    // The function `try` converts an error with: `to`'s `from`, through `From<from>` (D103). In
    // generic code it's the interface's, and each instance finds its impl.
    Item* error_conversion(Type* from, Type* to, Span site) {
        std::vector<Type*> arg{from};
        if (!satisfies(to, iface_instance(from_iface_, arg))) return nullptr;
        Item* f = from_iface_->members[0];
        if (from->open || to->open) return f;
        return impl_fn(f, {to, from}, site);
    }

    // A place such as `a.b[i].c` as its root and its steps from there, outermost first: a field's
    // index, or kIndexStep for `[i]`. False if the expression isn't a place.
    static constexpr std::uint32_t kIndexStep = 0xFFFFFFFF;
    struct SmallPath {
        static constexpr std::size_t kInline = 16;
        std::uint32_t buf[kInline];
        std::size_t n = 0;
        std::vector<std::uint32_t> extra;
        void clear() { n = 0; extra.clear(); }
        std::size_t size() const { return extra.empty() ? n : extra.size(); }
        std::uint32_t operator[](std::size_t i) const { return extra.empty() ? buf[i] : extra[i]; }
        void push_back(std::uint32_t v) {
            if (extra.empty()) {
                if (n < kInline) { buf[n++] = v; return; }
                extra.assign(buf, buf + n);
            }
            extra.push_back(v);
        }
        void reverse() {
            if (extra.empty()) std::reverse(buf, buf + n);
            else std::reverse(extra.begin(), extra.end());
        }
    };
    static bool place_path(const Expr* e, const Local*& root, SmallPath& path) {
        path.clear();
        while (e->kind == ExprKind::field || e->kind == ExprKind::index) {
            path.push_back(e->kind == ExprKind::index ? kIndexStep : e->field_index);
            e = e->lhs;
        }
        if ((e->kind != ExprKind::name && e->kind != ExprKind::self) || e->ref != Ref::local) return false;
        root = e->local;
        path.reverse();
        return true;
    }

    // Whether two places with the same root can be the same memory, or one part of the other:
    // only a different field at some step keeps them apart.
    static bool overlap(const SmallPath& a, const SmallPath& b) {
        for (std::size_t k = 0; k < a.size() && k < b.size(); k++) {
            if (a[k] != b[k] && a[k] != kIndexStep && b[k] != kIndexStep) return false;
        }
        return true;
    }

    // Whether the expression reads or writes the local anywhere. With `part`, only uses of the
    // local that can reach that place count, so `a.x` doesn't touch `a.y`.
    static bool mentions(const Expr* e, const Local* l, const SmallPath* part = nullptr) {
        if (!e) return false;
        if (part && (e->kind == ExprKind::field || e->kind == ExprKind::index)) {
            const Expr* base = e->lhs;
            while (base->kind == ExprKind::field || base->kind == ExprKind::index) base = base->lhs;
            if ((base->kind == ExprKind::name || base->kind == ExprKind::self) && base->ref == Ref::local && base->local == l) {
                const Local* root = nullptr;
                SmallPath path;
                if (place_path(e, root, path)) {
                    if (overlap(*part, path)) return true;
                    // A separate part, but its indexes are expressions of their own.
                    for (const Expr* x = e; x->kind == ExprKind::field || x->kind == ExprKind::index; x = x->lhs) {
                        if (x->kind == ExprKind::index && mentions(x->rhs, l, part)) return true;
                    }
                    return false;
                }
            }
        }
        if ((e->kind == ExprKind::name || e->kind == ExprKind::self) && e->local == l) return true;
        if (mentions(e->lhs, l, part) || mentions(e->rhs, l, part) || mentions(e->callee, l, part)) return true;
        for (const Arg& a : e->args) if (mentions(a.value, l, part)) return true;
        for (const Expr* x : e->parts->elems) if (mentions(x, l, part)) return true;
        for (const FieldInit& f : e->parts->fields) if (mentions(f.value, l, part)) return true;
        for (const Expr* x : e->parts->interpolations) if (mentions(x, l, part)) return true;
        if (mentions(e->parts->repeat, l, part) || mentions(e->cond, l, part) || mentions(e->parts->else_, l, part)) return true;
        if (mentions(e->block, l, part) || mentions(e->parts->scrutinee, l, part) || mentions(e->parts->body, l, part)) return true;
        for (const MatchArm& a : e->parts->arms) if (mentions(a.guard, l, part) || mentions(a.body, l, part)) return true;
        return false;
    }

    static bool mentions(const Block* b, const Local* l, const SmallPath* part = nullptr) {
        if (!b) return false;
        for (const Stmt* s : b->stmts) {
            if (mentions(s->value, l, part) || mentions(s->target, l, part) || mentions(s->else_, l, part) ||
                mentions(s->cond, l, part) || mentions(s->pool, l, part) || mentions(s->else_block, l, part) ||
                mentions(s->body, l, part))
                return true;
        }
        return mentions(b->tail, l, part);
    }

    // --- parallel for (D21) -------------------------------------------------------------------
    //
    // A `parallel for`'s iterations run at once, so no two may touch the same memory. An iteration
    // changes only places it reaches by indexing with the loop's own variable, as in `xs[k]`,
    // which no other iteration reaches, and it reads nothing another iteration changes. Places
    // are compared as paths from a local, as for D48, with each index step marked by what it
    // indexes with.

    static constexpr std::uint32_t kOwnStep = 0xFFFFFFFE;    // `[k]`, with the loop's own variable
    static constexpr std::uint32_t kFixedStep = 0xFFFFFFFD;  // an index that's the same in every iteration
    static constexpr std::uint32_t kLenStep = 0xFFFFFFFC;    // a list's length, from `len()`

    static bool index_step(std::uint32_t s) { return s == kIndexStep || s == kOwnStep || s == kFixedStep; }

    struct ParAccess {
        Local* root;
        std::vector<std::uint32_t> path;
        bool write;
        Expr* e;
    };

    // Whether the expression can differ between iterations: whether it uses a local declared in
    // the loop, the loop variable included. Nothing outside can change during the loop.
    bool par_varies(const ParLoop& pl, Expr* e) {
        if ((e->kind == ExprKind::name || e->kind == ExprKind::self) && e->ref == Ref::local) return !pl.outer.count(e->local);
        bool v = false;
        each_child(e, [&](Expr* x) { v = v || par_varies(pl, x); }, [&](Block* b) { v = v || par_varies(pl, b); });
        return v;
    }

    bool par_varies(const ParLoop& pl, Block* b) {
        bool v = false;
        each_child(b, [&](Expr* x) { v = v || par_varies(pl, x); }, [&](Block* c) { v = v || par_varies(pl, c); });
        return v;
    }

    void par_walk(ParLoop& pl, Expr* e, std::vector<ParAccess>& out) {
        switch (e->kind) {
            case ExprKind::name:
            case ExprKind::self:
            case ExprKind::field:
            case ExprKind::index:
            case ExprKind::unwrap:
                par_place(pl, e, false, out);
                return;
            case ExprKind::call:
                // A method's receiver is a place. `len()` reads only a list's length, which an
                // iteration changing an element doesn't change. A function value is read (D122).
                if (e->call == CallKind::value) {
                    par_walk(pl, e->callee, out);
                } else if (e->callee->kind == ExprKind::field) {
                    bool len = e->call == CallKind::builtin_method &&
                               (e->bmethod == BMethod::len || e->bmethod == BMethod::is_empty || e->bmethod == BMethod::capacity);
                    par_place(pl, e->callee->lhs, len, out);
                }
                for (Arg& a : e->args) par_walk(pl, a.value, out);
                if (e->parts->trailing) par_walk(pl, e->parts->trailing, out);
                return;
            default:
                each_child(e, [&](Expr* x) { par_walk(pl, x, out); }, [&](Block* b) { par_walk(pl, b, out); });
                return;
        }
    }

    void par_walk(ParLoop& pl, Block* b, std::vector<ParAccess>& out) {
        each_child(b, [&](Expr* x) { par_walk(pl, x, out); }, [&](Block* c) { par_walk(pl, c, out); });
    }

    // A place such as `a.b[k].c`: an access, if it's rooted at a local from outside the loop.
    void par_place(ParLoop& pl, Expr* e, bool len, std::vector<ParAccess>& out) {
        std::vector<std::uint32_t> path;
        Expr* x = e;
        for (;; x = x->lhs) {
            if (x->kind == ExprKind::field) {
                path.push_back(x->field_index);
            } else if (x->kind == ExprKind::index) {
                Expr* i = x->rhs;
                bool own = pl.index && i->kind == ExprKind::name && i->ref == Ref::local && i->local == pl.index;
                path.push_back(own ? kOwnStep : par_varies(pl, i) ? kIndexStep : kFixedStep);
                par_walk(pl, i, out);
            } else if (x->kind != ExprKind::unwrap) {
                break;  // an optional's value is part of the optional
            }
        }
        if (x->kind == ExprKind::name || x->kind == ExprKind::self) {
            if (x->ref == Ref::local && pl.outer.count(x->local)) {
                std::reverse(path.begin(), path.end());
                if (len) path.push_back(kLenStep);
                out.push_back({x->local, std::move(path), pl.writes.count(e) != 0, e});
            }
            return;
        }
        par_walk(pl, x, out);  // part of a value worked out here, such as a call's result
    }

    // Whether another iteration's write `w` can reach what read `r` reads.
    static bool par_conflict(const std::vector<std::uint32_t>& r, const std::vector<std::uint32_t>& w) {
        for (std::size_t k = 0; k < r.size() && k < w.size(); k++) {
            if (r[k] == kOwnStep && w[k] == kOwnStep) return false;  // both in this iteration's own element
            if (r[k] == kLenStep || w[k] == kLenStep) return false;  // a list's length, which elements don't hold
            if (!index_step(r[k]) && !index_step(w[k]) && r[k] != w[k]) return false;
        }
        return true;
    }

    void par_check(ParLoop& pl) {
        std::vector<ParAccess> acc;
        par_walk(pl, pl.s->body, acc);
        std::string k = pl.index ? q(text(pl.index->name)) : std::string("the loop variable");
        std::string own = !pl.element ? "its own elements, indexed with " + k + " itself"
                          : pl.s->iter_mut ? "its own element, through " + q(text(pl.element->name))
                                           : "its own locals; to change each element, go over them with " +
                                                 q("parallel for " + std::string(text(pl.element->name)) + " in mut ...");
        // A write must go through `[k]`, reached through fields and indexes that are the same in
        // every iteration, so each iteration's is somewhere else.
        std::vector<bool> bad(acc.size(), false);
        for (std::size_t i = 0; i < acc.size(); i++) {
            if (!acc[i].write) continue;
            const std::vector<std::uint32_t>& path = acc[i].path;
            std::size_t at = 0;
            while (at < path.size() && path[at] != kOwnStep && path[at] != kIndexStep) at++;
            if (at < path.size() && path[at] == kOwnStep) continue;
            bad[i] = true;
            std::string place = q(literal_source(acc[i].e));
            bool indexed = std::any_of(path.begin(), path.end(), index_step);
            if (acc[i].e->type && acc[i].e->type->kind == TypeKind::arena) {
                error(acc[i].e->span, "taking memory from " + place + " changes it, and " +
                                          (indexed ? "more than one iteration of the `parallel for` can reach it"
                                                   : "every iteration of the `parallel for` shares it") +
                                          "; give each iteration an arena of its own, as in " +
                                          q("arenas[" + std::string(text(pl.index ? pl.index->name : n_underscore_)) + "].list<T>()"));
                continue;
            }
            error(acc[i].e->span, (indexed ? place + " can be reached by more than one iteration of the `parallel for`"
                                           : place + " is shared by every iteration of the `parallel for`") +
                                      ", so it can't be changed here; an iteration can change only " + own);
        }
        // A read can't reach what another iteration writes. One error for each place read.
        std::vector<std::pair<const Local*, std::vector<std::uint32_t>>> reported;
        for (std::size_t i = 0; i < acc.size(); i++) {
            if (acc[i].write) continue;
            for (std::size_t j = 0; j < acc.size(); j++) {
                if (!acc[j].write || bad[j] || acc[j].root != acc[i].root) continue;
                if (!par_conflict(acc[i].path, acc[j].path)) continue;
                std::pair<const Local*, std::vector<std::uint32_t>> key{acc[i].root, acc[i].path};
                if (std::find(reported.begin(), reported.end(), key) != reported.end()) break;
                reported.push_back(std::move(key));
                error(acc[i].e->span, q(literal_source(acc[i].e)) + " can't be read in this `parallel for`, since " +
                                          "other iterations change it, or part of it, at the same time");
                note(acc[j].e->span, "they change it here");
                break;
            }
        }
        std::vector<Capture> caps;
        for (const ParAccess& a : acc) {
            auto it = std::find_if(caps.begin(), caps.end(), [&](const Capture& c) { return c.local == a.root; });
            if (it == caps.end()) {
                caps.push_back({a.root, false});
                it = caps.end() - 1;
            }
            if (a.write) it->written = true;
        }
        for (const Capture& c : caps) c.local->captured = true;
        pl.s->captures = ctx_.arena.copy(caps);
    }

    Type* construct(Expr* e, Type* t, Type* expected) {
        if (is_identity(t)) {
            if (!expected || expected->generic != t->generic) {
                if (!expected || !is_bad(expected)) {
                    error(e->span, "can't tell what types this " + q(text(t->generic->name)) + " has; give them, as in " +
                                       q(std::string(text(t->generic->name)) + "<...>()") + ", or give the variable a type");
                }
                check_args(e);
                return T.error;
            }
            t = expected;
        }
        ensure_filled(t);
        Item* s = t->item;
        use_item(s->origin ? s->origin : s);
        e->call = CallKind::construct;
        if (s->c_union) {
            error(e->span, name_of(t) + " is a C union, which holds one field at a time; give it one, as in " +
                               q(std::string(t->name) + " { " + std::string(s->fields.empty() ? "field" : text(s->fields[0].name)) + ": value }"));
            check_args(e);
            return T.error;
        }
        if (!e->args.empty()) {
            error(e->span, "build " + a_type(t) + " with " + q(std::string(t->name) + " { field: value }") +
                               "; " + q(std::string(t->name) + "()") + " takes no arguments");
            check_args(e);
            return T.error;
        }
        for (const FieldDecl& f : s->fields) {
            if (!f.default_value) {
                error(e->span, q(std::string(t->name) + "()") + " needs every field to have a default, but " +
                                   q(text(f.name)) + " has none");
                return T.error;
            }
        }
        // Every default is a constant, so the whole value is one, and can be another field's
        // default: `style: Style = Style()`.
        e->is_const = true;
        return t;
    }

    Expr* single_arg(Expr* e, const char* what) {
        if (e->args.size() != 1 || e->args[0].name || e->args[0].is_mut) {
            error(e->span, std::string(what) + " takes one argument");
            check_args(e);
            return nullptr;
        }
        return e->args[0].value;
    }

    Type* conversion(Expr* e, Type* to, Conv conv) {
        Expr* a = single_arg(e, "a conversion");
        if (!a) return T.error;
        e->call = CallKind::convert;
        e->conv = conv;
        e->named_type = to;
        Type* from = check(a, nullptr);
        if (is_bad(from)) return T.error;
        std::string target(to->name);
        if (from->kind == TypeKind::enum_) {
            // An enum with a representation converts as that integer type does.
            if (from->has_data || !from->item->repr) {
                error(e->span, name_of(from) + " has no number to convert; give it a representation, such as " +
                                   q("enum " + std::string(from->name) + ": u8"));
                return T.error;
            }
            from = from->repr;
            if (from == to) {
                if (conv != Conv::exact) {
                    error(e->span, name_of(a->type) + " converts to " + a_type(to) + " exactly; write " + q(target + "(...)"));
                    return T.error;
                }
                if (a->has_bits) set_int(e, to, a->const_bits);
                return to;
            }
        } else if (from == to) {
            error(e->span, (a->kind == ExprKind::name ? q(text(a->path.parts[0])) : std::string("this")) +
                               " is already " + a_type(to) + "; remove the conversion");
            return T.error;
        }
        bool convertible = (is_integral(from) || is_float(from)) && (is_integral(to) || is_float(to));
        if (!convertible) {
            if (to->kind == TypeKind::enum_) {
                error(e->span, "convert a number to an enum with " + q(std::string(to->name) + ".try_from(...)"));
            } else if (from->kind == TypeKind::bool_ || to->kind == TypeKind::bool_) {
                error(e->span, "bools don't convert to or from numbers; write `if b { 1 } else { 0 }`");
            } else {
                error(e->span, "there's no conversion from " + name_of(from) + " to " + name_of(to));
            }
            return T.error;
        }
        bool exact = exact_conversion(from, to);
        switch (conv) {
            case Conv::exact:
                if (!exact) {
                    error(e->span, name_of(from) + " to " + name_of(to) + " can lose information; " + lossy_hint(from, to));
                    if (a->kind == ExprKind::int_lit && is_int(to)) {
                        note(a->span, "for a literal, write it with a suffix: " + q(std::string(a->literal->digits) + target));
                    }
                    return T.error;
                }
                break;
            case Conv::wrap:
                if (!is_integral(from) || !(is_int(to) || to->kind == TypeKind::char_)) {
                    error(e->span, q(target + ".wrap") + " converts between integer types; " + lossy_hint(from, to));
                    return T.error;
                }
                if (exact) {
                    error(e->span, name_of(from) + " to " + name_of(to) + " can't lose information; write " + q(target + "(...)"));
                    return T.error;
                }
                break;
            case Conv::saturate:
                if (!(to == T.i32 || to == T.i64)) {
                    error(e->span, "only `i32.saturate` and `i64.saturate` exist, matching Java's casts; Java's "
                                   "`(byte) f` is `i8.wrap(i32.saturate(f))`");
                    return T.error;
                }
                if (!is_float(from)) {
                    error(e->span, q(target + ".saturate") + " converts a float; " +
                                       (exact ? "write " + q(target + "(...)") : lossy_hint(from, to)));
                    return T.error;
                }
                break;
            case Conv::round:
                // Java's two: `Math.round(double)` gives a `long`, and `Math.round(float)` an `int`.
                if (!(to == T.i32 || to == T.i64)) {
                    error(e->span, "only `i32.round` and `i64.round` exist, matching Java's `Math.round`");
                    return T.error;
                }
                if (!is_float(from)) {
                    error(e->span, q(target + ".round") + " rounds a float; " +
                                       (exact ? "write " + q(target + "(...)") : lossy_hint(from, to)));
                    return T.error;
                }
                if (to == T.i64 && from != T.f64) {
                    error(e->span, "`i64.round` takes an `f64`, as Java's `Math.round(double)` does; for an `f32`, "
                                   "it's `i32.round`, or `i64.round(f64(f))`");
                    return T.error;
                }
                if (to == T.i32 && from != T.f32) {
                    error(e->span, "`i32.round` takes an `f32`, as Java's `Math.round(float)` does; for an `f64`, "
                                   "it's `i64.round`");
                    if (a->kind == ExprKind::float_lit) {
                        note(a->span, "for a literal, write it with a suffix: " + q(std::string(a->literal->digits) + "f32"));
                    }
                    return T.error;
                }
                break;
            case Conv::nearest:
                if (!is_float(to)) {
                    error(e->span, q(target + ".nearest") + " doesn't exist; it rounds to a float type");
                    return T.error;
                }
                if (exact) {
                    error(e->span, name_of(from) + " to " + name_of(to) + " is exact; write " + q(target + "(...)"));
                    return T.error;
                }
                break;
            case Conv::none: break;
        }
        if (a->has_bits && is_integral(from) && is_integral(to)) {
            set_int(e, to, a->const_bits);
        } else if (a->is_const && conv != Conv::saturate && conv != Conv::round) {
            // `saturate` and `round` are calls in C, which a constant's value can't hold.
            e->is_const = true;
        }
        return to;
    }

    // `const DATA: [u8; 1024] = embed("data.bin")` (CLX-238): the file's bytes as the constant,
    // read where the program is built, as Rust's `include_bytes!` reads them. The checker only
    // looks at the file's size; its bytes go into the program through the assembler.
    Type* embed_call(Expr* e, Type* expected) {
        const char* form = "`embed` is a constant's whole value, an array of integers the file fills: "
                           "`const DATA: [u8; 1024] = embed(\"data.bin\")`";
        Item* c = current_item_;
        // CLX-968: before the file is looked for, so an error doesn't say whether it's there. The checker
        // comes here after the attributes have run, so it's the same in the code they generated.
        const Module* in = c ? c->module : scope_ ? scope_->module : nullptr;
        if (S_.check_opt.sealed && (!in || in->untrusted)) {
            error(e->span, "`embed` puts a file of this computer's in the program, so it isn't allowed in `--sealed` builds, but in a "
                           "package whose folder is named with `--trust-package`");
            return T.error;
        }
        if (!c || c->kind != ItemKind::const_ || c->value != e || !expected || expected->kind != TypeKind::array ||
            !is_int(expected->elem)) {
            error(e->span, form);
            check_args(e);
            return T.error;
        }
        if (e->args.size() != 1 || e->args[0].value->kind != ExprKind::string_lit ||
            !e->args[0].value->parts->interpolations.empty()) {
            error(e->span, "`embed` takes the file's path, as a string with no `{...}` in it, from the folder of the "
                           "file it's in: `embed(\"data.bin\")`");
            check_args(e);
            return T.error;
        }
        Expr* arg = e->args[0].value;
        arg->type = T.str;
        std::string written;
        for (const StringPart& p : arg->literal->parts) written += p.text;
        namespace fs = std::filesystem;
        auto utf8 = [](const fs::path& p) {
            std::u8string s = p.generic_u8string();
            return std::string(s.begin(), s.end());
        };
        std::error_code ec;
        fs::path from = fs::path(ctx_.sources.file(e->span.file).path).parent_path();
        fs::path file =
            fs::absolute(from / fs::path(std::u8string(written.begin(), written.end())), ec).lexically_normal();
        std::string shown = q(written);
        if (ec || !fs::is_regular_file(file, ec)) {
            error(arg->span, "there's no file " + shown + " to embed: " + q(utf8(file)) + " isn't one");
            return T.error;
        }
        std::uint64_t size = fs::file_size(file, ec);
        auto time = fs::last_write_time(file, ec).time_since_epoch().count();
        std::string full = utf8(file);
        if (ec) {
            error(arg->span, "can't read the file " + shown + " to embed");
            return T.error;
        }
        if (full.find('"') != std::string::npos || full.find('\n') != std::string::npos ||
            full.find('\\') != std::string::npos) {
            error(arg->span, "the path of " + shown + " has a `\"`, a `\\` or a line break in it, which the assembler can't take");
            return T.error;
        }
        if (size == 0) {
            error(arg->span, shown + " is empty, and an embedded array can't be");
            return T.error;
        }
        std::uint64_t width = expected->elem->bits / 8;
        if (size != expected->length * width) {
            std::string unit(expected->elem->name);
            if (size % width != 0) {
                error(arg->span, shown + " is " + std::to_string(size) + " bytes, which isn't a whole number of " +
                                     q(unit) + "s");
            } else {
                error(arg->span, shown + " is " + std::to_string(size) + " bytes, so the array is `[" + unit + "; " +
                                     std::to_string(size / width) + "]`, not `[" + unit + "; " +
                                     std::to_string(expected->length) + "]`");
            }
            return T.error;
        }
        c->embed_file = ctx_.arena.copy(full);
        c->embed_size = size;
        c->embed_time = static_cast<std::int64_t>(time);
        e->is_const = true;
        return expected;
    }

    Type* builtin_call(Expr* e, Builtin b, Type* expected = nullptr) {
        if (b == Builtin::embed) {
            e->call = CallKind::builtin;
            e->builtin = b;
            return embed_call(e, expected);
        }
        if (b == Builtin::addr_of) {
            e->call = CallKind::builtin;
            e->builtin = b;
            return addr_of_call(e);
        }
        if (b == Builtin::null_ptr) {
            e->call = CallKind::builtin;
            e->builtin = b;
            return null_ptr_call(e, expected);
        }
        e->call = CallKind::builtin;
        e->builtin = b;
        for (Arg& a : e->args) {
            if (a.name || a.is_mut) error(a.span, "this argument can't be named or `mut`");
        }
        auto message = [&](Expr* m) {
            if (m->kind == ExprKind::string_lit) {
                m->type = string_literal(m, nullptr, true);
            } else {
                Type* t = check(m, nullptr);
                if (!is_bad(t) && t != T.str && t != T.string) error(m->span, "expected a string, found " + name_of(t));
            }
        };
        switch (b) {
            case Builtin::print:
            case Builtin::println:
            case Builtin::eprint:
            case Builtin::eprintln: {
                bool line = b == Builtin::println || b == Builtin::eprintln;
                if (e->args.size() > 1 || (!line && e->args.empty())) {
                    error(e->span, "`" + std::string(text(e->callee->path.parts[0])) + "` takes " +
                                       (line ? "one string, or nothing" : "one string"));
                    return T.unit;
                }
                if (!e->args.empty()) message(e->args[0].value);
                return T.unit;
            }
            case Builtin::panic:
                if (e->args.size() != 1) {
                    error(e->span, "`panic` takes one string: the message");
                    return T.never;
                }
                message(e->args[0].value);
                return T.never;
            case Builtin::assert_:
                if (e->args.empty() || e->args.size() > 2) {
                    error(e->span, "`assert` takes a condition, and optionally a message");
                    return T.unit;
                }
                check(e->args[0].value, T.bool_);
                if (e->args[0].value->kind == ExprKind::bool_lit) {
                    error(e->args[0].value->span, e->args[0].value->bool_value ? "this assertion always holds"
                                                                               : "write `panic(...)` for an assertion that always fails");
                }
                if (e->args.size() == 2) message(e->args[1].value);
                return T.unit;
            case Builtin::caller: {
                // CLX-175: the place a `@track_caller` function was called from, which it's given
                // as a hidden parameter. A `parallel for`'s body is a function of its own.
                Item* make = prog_.caller_from;
                check_signature(make);
                if (!e->args.empty()) {
                    error(e->span, "`caller` takes nothing: `caller()` is the place that called this function");
                    check_args(e);
                } else if (!fn_ || !fn_->track_caller) {
                    error(e->span, "`caller()` is for a `@track_caller` function, which is given the place that called it; mark " +
                                       std::string(fn_ ? q(text(fn_->name)) + " `@track_caller`" : "the function `@track_caller`") +
                                       ", or name a `caller` of your own");
                } else if (!closures_.empty()) {
                    error(e->span, "`caller()` can't be in a closure, which is a function of its own; read it outside the closure");
                } else if (!par_.empty()) {
                    error(e->span, "`caller()` can't be in a `parallel for`, whose iterations run on threads of their own; "
                                   "read it before the loop");
                }
                use_item(make);
                e->item = make;
                return make->result_type;
            }
            case Builtin::embed:
            case Builtin::addr_of:
            case Builtin::null_ptr:
            case Builtin::none: break;
        }
        return T.error;
    }

    // CLX-389: `null_ptr<T>()`, a `*T` that points nowhere, as C's `NULL`, for a C function's
    // optional `T*`. Its `T` is the one written, or else the one the pointer expected points to,
    // as a generic function's comes from the type its result is expected to have. It's a
    // pointer, so only `unsafe` code has it.
    Type* null_ptr_call(Expr* e, Type* expected) {
        Expr* callee = e->callee;
        if (!e->args.empty()) {
            error(e->span, "`null_ptr` takes nothing: `null_ptr<u8>()` is a `*u8` that points nowhere");
            check_args(e);
            return T.error;
        }
        if (callee->parts->type_args.size() > 1) {
            error(callee->parts->type_args[1]->span, "`null_ptr` takes one generic argument, the type it points to: `null_ptr<u8>()`");
            return T.error;
        }
        if (callee->parts->type_args.empty()) {
            if (expected && expected->kind == TypeKind::pointer) return expected;
            error(e->span, "can't tell what `null_ptr` points to here; give it, as in `null_ptr<u8>()`");
            return T.error;
        }
        Type* to = resolve_type(callee->parts->type_args[0], true);
        if (is_bad(to)) return T.error;
        if (to->kind == TypeKind::unit || to->kind == TypeKind::never) {
            error(callee->parts->type_args[0]->span, "a pointer can't point to " + name_of(to) + "; point to a `u8`");
            return T.error;
        }
        return T.pointer_of(to, false);
    }

    // CLX-389: `addr.to_ptr<T>()`, a `*T` at the address `addr`, as C's `(T*)addr`, and
    // `addr.to_fn<F>()`, the C function there, as `extern "C" fn` type `F`: `p.addr()` and
    // `f.addr()` the other way, for an address worked out as a number, such as a library's base
    // and an offset into it. Nothing checks that anything is there, so both need `unsafe`.
    Type* address_method(Expr* e, Type* recv) {
        Expr* callee = e->callee;
        std::string_view m = text(callee->member);
        bool fn = m == "to_fn";
        std::string example = fn ? "`addr.to_fn<extern \"C\" fn(i32) -> i32>()`" : "`addr.to_ptr<u8>()`";
        if (!recv->is_usize) {
            std::string how = callee->lhs->kind == ExprKind::int_lit
                                  ? "write the address as one, as in `4096usize`"
                                  : "convert it with " + q(std::string(exact_conversion(recv, T.usize) ? "usize(...)" : "usize.wrap(...)"));
            error(callee->lhs->span, q(m) + " takes an address as a `usize`, and this is " + a_type(recv) + "; " + how);
            check_args(e);
            return T.error;
        }
        if (callee->parts->type_args.size() != 1) {
            error(callee->span, q(m) + " takes one generic argument, the type: " + example);
            check_args(e);
            return T.error;
        }
        if (!e->args.empty()) {
            error(e->span, q(m) + " takes no arguments: " + example);
            check_args(e);
            return T.error;
        }
        Type* to = resolve_type(callee->parts->type_args[0], true);
        if (is_bad(to)) return T.error;
        Type* result = to;
        if (fn) {
            if (to->kind != TypeKind::fn_ || !to->c_abi) {
                error(callee->parts->type_args[0]->span, "`to_fn` makes a C function from an address, so its type is an "
                                                  "`extern \"C\" fn(...)`, not " + a_type(to));
                return T.error;
            }
        } else {
            if (to->kind == TypeKind::unit || to->kind == TypeKind::never) {
                error(callee->parts->type_args[0]->span, "a pointer can't point to " + name_of(to) + "; point to a `u8`");
                return T.error;
            }
            result = T.pointer_of(to, false);
        }
        if (unsafe_depth_ == 0) {
            error(callee->span, fn ? "making a C function from an address needs `unsafe`, since nothing checks what's there; "
                                     "write `unsafe { addr.to_fn<F>() }`"
                                   : "making a pointer from an address needs `unsafe`, since nothing checks what's there; "
                                     "write `unsafe { addr.to_ptr<T>() }`");
            check_args(e);
            return T.error;
        }
        unsafe_used_ = true;
        e->call = CallKind::builtin_method;
        e->bmethod = fn ? BMethod::addr_to_fn : BMethod::addr_to_ptr;
        return result;
    }

    // CLX-717: `addr_of(place)`, a `*const T` to a variable, or a field or element of one, where it
    // is, and `addr_of(mut place)` a `*T`, which can change it, so its place must be one that can
    // be changed. It's a pointer, so only `unsafe` code has it; nothing checks that the place
    // stays where it is while the pointer's used.
    Type* addr_of_call(Expr* e) {
        if (e->args.size() != 1 || e->args[0].name) {
            error(e->span, "`addr_of` takes one place: `addr_of(x)` gives a `*const T` to it, and `addr_of(mut x)` a `*T`");
            check_args(e);
            return T.error;
        }
        Arg& a = e->args[0];
        Type* t = check(a.value, nullptr);
        if (is_bad(t)) return T.error;
        Local* root = addressable(a.value) ? place_root(a.value) : nullptr;
        if (!root) {
            error(a.value->span, "`addr_of` takes a variable, or a field, element or box value of one, whose address stays "
                                 "the same; to point at another value, put it in a variable first");
            return T.error;
        }
        if (a.is_mut) require_writable(a.value, root, false);
        return T.pointer_of(t, !a.is_mut);
    }

    // Whether `e` is a variable, or a field of one, an element of a list, an array or a deque, or a
    // box's or a `Shared`'s value, at any depth: a place with an address of its own.
    static bool addressable(const Expr* e) {
        for (; e->kind == ExprKind::field || e->kind == ExprKind::index; e = e->lhs) {
            if (e->ref != Ref::none || e->item) return false;
            if (e->kind == ExprKind::index && !e->box_value) {
                const Type* at = e->lhs->type;
                if (!at || (at->kind != TypeKind::list && at->kind != TypeKind::array && at->kind != TypeKind::deque)) return false;
            }
        }
        return e->kind == ExprKind::name || e->kind == ExprKind::self;
    }

    // `List<i32>()`: an empty list, from the generic argument or the type expected.
    Type* list_call(Expr* e, Type* expected) {
        Expr* callee = e->callee;
        callee->ref = Ref::type;
        Type* t = nullptr;
        if (callee->parts->type_args.size() == 1) {
            Type* elem = resolve_type(callee->parts->type_args[0]);
            if (is_bad(elem)) return T.error;
            if (elem->kind == TypeKind::unit || elem->kind == TypeKind::never) {
                error(callee->parts->type_args[0]->span, "a list can't hold " + name_of(elem));
                return T.error;
            }
            t = T.list_of(elem);
        } else if (!callee->parts->type_args.empty()) {
            error(callee->span, "`List` takes one generic argument, the type of its elements: `List<i32>()`");
            return T.error;
        } else if (expected && expected->kind == TypeKind::list && !expected->heap && !expected->boxed) {
            t = expected;
        } else {
            check_args(e);
            if (expected && is_bad(expected)) return T.error;
            error(e->span, "can't tell what this list holds; give it, as in `List<i32>()`, or give the variable a type");
            return T.error;
        }
        check_args(e);
        if (!e->args.empty()) {
            error(e->args[0].span, "`List<T>()` takes no arguments; push the elements, or write them as `[a, b]`");
            return T.error;
        }
        callee->named_type = t;
        e->call = CallKind::construct;
        e->is_const = true;
        return t;
    }

    // `Deque<i32>()`: an empty deque, from the generic argument or the type expected.
    Type* deque_call(Expr* e, Type* expected) {
        Expr* callee = e->callee;
        callee->ref = Ref::type;
        Type* t = nullptr;
        if (callee->parts->type_args.size() == 1) {
            Type* elem = resolve_type(callee->parts->type_args[0]);
            if (is_bad(elem)) return T.error;
            if (elem->kind == TypeKind::unit || elem->kind == TypeKind::never) {
                error(callee->parts->type_args[0]->span, "a deque can't hold " + name_of(elem));
                return T.error;
            }
            t = T.deque_of(elem);
        } else if (!callee->parts->type_args.empty()) {
            error(callee->span, "`Deque` takes one generic argument, the type of its elements: `Deque<i32>()`");
            return T.error;
        } else if (expected && expected->kind == TypeKind::deque) {
            t = expected;
        } else {
            check_args(e);
            if (expected && is_bad(expected)) return T.error;
            error(e->span, "can't tell what this deque holds; give it, as in `Deque<i32>()`, or give the variable a type");
            return T.error;
        }
        check_args(e);
        if (!e->args.empty()) {
            error(e->args[0].span, "`Deque<T>()` takes no arguments; push the elements, or write them as `[a, b]`");
            return T.error;
        }
        callee->named_type = t;
        e->call = CallKind::construct;
        e->is_const = true;
        return t;
    }

    // Whether a slot map can hold `elem`, and if not, why not at `at`.
    bool slot_elem(Type* elem, Span at) {
        if (elem->kind == TypeKind::unit || elem->kind == TypeKind::never) {
            error(at, "a slot map can't hold " + name_of(elem));
            return false;
        }
        return true;
    }

    // `SlotMap<Entity>()`: an empty slot map, from the generic argument or the type expected
    // (CLX-69). It allocates nothing until a value goes in.
    Type* slot_map_call(Expr* e, Type* expected) {
        Expr* callee = e->callee;
        callee->ref = Ref::type;
        Type* t = nullptr;
        if (callee->parts->type_args.size() == 1) {
            Type* elem = resolve_type(callee->parts->type_args[0]);
            if (is_bad(elem) || !slot_elem(elem, callee->parts->type_args[0]->span)) return T.error;
            t = T.slot_map_of(elem);
        } else if (!callee->parts->type_args.empty()) {
            error(callee->span, "`SlotMap` takes one generic argument, the type of its values: `SlotMap<Entity>()`");
            return T.error;
        } else if (expected && expected->kind == TypeKind::slot_map) {
            t = expected;
        } else {
            check_args(e);
            if (expected && is_bad(expected)) return T.error;
            error(e->span, "can't tell what this slot map holds; give it, as in `SlotMap<Entity>()`, or give the variable a type");
            return T.error;
        }
        check_args(e);
        if (!e->args.empty()) {
            error(e->args[0].span, "`SlotMap<T>()` takes no arguments; put the values in with `insert`");
            return T.error;
        }
        callee->named_type = t;
        e->call = CallKind::construct;
        e->is_const = true;
        return t;
    }

    // `Arena()` and `Arena(n)`: an arena whose first chunk holds at least `n` bytes (D114).
    Type* arena_call(Expr* e) {
        Expr* callee = e->callee;
        callee->ref = Ref::type;
        if (!callee->parts->type_args.empty()) {
            error(callee->parts->type_args[0]->span, "`Arena` doesn't take generic arguments; the lists made from it do: `a.list<i32>()`");
            check_args(e);
            return T.error;
        }
        if (e->args.size() > 1) {
            error(e->span, "`Arena` takes no arguments, or one: how many bytes its first chunk holds");
            check_args(e);
            return T.error;
        }
        for (Arg& a : e->args) {
            if (a.name || a.is_mut) error(a.span, "this argument can't be named or `mut`");
            check(a.value, T.usize);
        }
        callee->named_type = T.arena;
        e->call = CallKind::construct;
        return T.arena;
    }

    // `a.list<T>()`, `a.reset()` and `a.used()` (D114).
    Type* arena_method(Expr* e, Type* recv, Type* expected) {
        (void)recv;
        Expr* callee = e->callee;
        std::string_view m = text(callee->member);
        e->call = CallKind::builtin_method;
        if (m == "list") {
            Type* elem = nullptr;
            if (callee->parts->type_args.size() == 1) {
                elem = resolve_type(callee->parts->type_args[0]);
                if (is_bad(elem) || !arena_elem(elem, callee->parts->type_args[0]->span)) elem = T.error;
            } else if (!callee->parts->type_args.empty()) {
                error(callee->parts->type_args[0]->span, "`list` takes one generic argument, the type of its elements: `a.list<i32>()`");
                elem = T.error;
            } else if (expected && expected->arena_list) {
                elem = expected->elem;
            } else if (!expected || !is_bad(expected)) {
                error(e->span, "can't tell what this list holds; give it, as in `a.list<i32>()`, or give the variable a type");
                elem = T.error;
            } else {
                elem = T.error;
            }
            if (e->args.size() > 1) {
                error(e->span, "`list` takes no arguments, or one: how many elements to make room for");
                elem = T.error;
            }
            for (Arg& a : e->args) {
                if (a.name || a.is_mut) error(a.span, "this argument can't be named or `mut`");
                check(a.value, T.usize);
            }
            e->bmethod = BMethod::arena_list;
            if (e != let_value_) {
                error(e->span, "an arena list is made in a `let` of its own, as in `var xs = a.list<i32>()`, which holds "
                               "the arena until its block ends");
                return T.error;
            }
            Local* root = place_root(callee->lhs);
            if (!root) {
                error(callee->lhs->span, "an arena list is made from an arena in a variable or a field, which the list holds "
                                         "until its block ends");
                return T.error;
            }
            // Taking memory changes the arena, so a `parallel for` can only take it from one of its
            // own arenas: one indexed by its variable.
            for (ParLoop& p : par_) {
                if (p.outer.count(root)) p.writes.insert(callee->lhs);
            }
            if (is_bad(elem)) return T.error;
            return T.arena_list_of(elem);
        }
        BMethod b = BMethod::none;
        Type* result = T.unit;
        if (m == "reset") b = BMethod::arena_reset;
        else if (m == "used") b = BMethod::arena_used, result = T.usize;
        if (b == BMethod::none) {
            std::string hint = m == "alloc" || m == "alloc_slice" || m == "vec" ? "; make a list from it with `list<T>()`"
                               : m == "clear" || m == "free"                  ? "; free everything in it with `reset()`"
                                                                              : "";
            error(callee->span, "`Arena` has no method " + q(m) + hint);
            check_args(e);
            return T.error;
        }
        e->bmethod = b;
        if (!callee->parts->type_args.empty()) error(callee->parts->type_args[0]->span, q(m) + " doesn't take generic arguments");
        check_args(e);
        if (!e->args.empty()) {
            error(e->span, q(m) + " takes no arguments");
            return T.error;
        }
        if (b == BMethod::arena_reset) {
            if (Local* root = place_root(callee->lhs)) require_writable(callee->lhs, root, false);
            else error(callee->lhs->span, "`reset` changes the arena, so call it on a variable");
        }
        return result;
    }

    // --- threads and queues (D121) ------------------------------------------------------------

    // A queue's messages go to another thread, so they're `Send`.
    bool queue_elem(Type* elem, Span at) {
        if (elem->kind == TypeKind::unit || elem->kind == TypeKind::never) {
            error(at, "a queue can't carry " + name_of(elem));
            return false;
        }
        if (!is_send(elem)) {
            error(at, name_of(elem) + " isn't `Send`, so it can't go to another thread in a queue" +
                          (elem->kind == TypeKind::param ? "; give " + q(elem->name) + " the bound `Send`" : std::string()));
            return false;
        }
        return true;
    }

    // A receiving end of a queue, a thread or a library in `t`, which can't be copied, or null. A
    // sending end can: its copy is another end of the same queue, as `share()` makes, so a value
    // that sends to a service copies with it. Each struct and enum is gone into once, as `is_copy`
    // goes into them, so types that hold each other through lists take one path down rather than
    // one for each way.
    const Type* handle_inside(const Type* t) {
        std::unique_lock<std::recursive_mutex> lock(S_.type_inst_mu, std::defer_lock);
        if (S_.parallel && t && t->open) lock.lock();
        if (t && t->open) {
            std::unordered_set<const Type*> seen_t;
            std::vector<const Item*> active_g;
            ensure_filled_shallow(t, seen_t, active_g);
        }
        std::vector<const Item*> seen;
        return handle_inside(t, 0, seen);
    }

    const Type* handle_inside(const Type* t, int depth, std::vector<const Item*>& seen) {
        if (depth > 64) return nullptr;
        if (t->kind == TypeKind::struct_ || t->kind == TypeKind::enum_) {
            if (!t->item->resolved && t->generic) {
                for (const Item* p : seen) {
                    if (p == t->generic || p->origin == t->generic) return nullptr;
                }
            }
            if (std::find(seen.begin(), seen.end(), t->item) != seen.end()) return nullptr;
            seen.push_back(t->item);
        }
        switch (t->kind) {
            case TypeKind::receiver: case TypeKind::thread: case TypeKind::library: return t;
            case TypeKind::list:
                // A copy of a `Shared` is one more owner of the same value.
                if (t->shared) return nullptr;
                return handle_inside(t->elem, depth + 1, seen);
            case TypeKind::optional: case TypeKind::array: case TypeKind::deque: case TypeKind::set: case TypeKind::slot_map:
                return handle_inside(t->elem, depth + 1, seen);
            case TypeKind::map:
                if (const Type* h = handle_inside(t->key, depth + 1, seen)) return h;
                return handle_inside(t->elem, depth + 1, seen);
            case TypeKind::tuple:
                for (const Type* e : t->elems) {
                    if (const Type* h = handle_inside(e, depth + 1, seen)) return h;
                }
                return nullptr;
            case TypeKind::struct_: {
                if (t->item->is_handle) return t;
                const Item* s = t->item->resolved ? t->item : t->generic ? t->generic : t->item;
                for (const FieldDecl& f : s->fields) {
                    if (!f.resolved) continue;
                    if (const Type* h = handle_inside(f.resolved, depth + 1, seen)) return h;
                }
                return nullptr;
            }
            case TypeKind::enum_: {
                const Item* en = t->item->resolved ? t->item : t->generic ? t->generic : t->item;
                for (const VariantDecl& v : en->variants) {
                    for (const Type* x : v.types) {
                        if (const Type* h = handle_inside(x, depth + 1, seen)) return h;
                    }
                }
                return nullptr;
            }
            default: return nullptr;
        }
    }

    // `std.pool.Pool`, or null when the program doesn't have `std.pool`.
    Item* pool_item() { return S_.pool_item; }

    // `parallel(pool) for`: the loop runs on `pool`, a `Pool` from `std.pool` in a variable or a
    // part of one, which it only reads (CLX-71).
    void check_pool(Expr* e) {
        Type* t = check(e, nullptr);
        if (is_bad(t)) return;
        Item* pool = pool_item();
        if (!pool || t->kind != TypeKind::struct_ || t->item != pool) {
            error(e->span, "`parallel(...)` takes the pool the loop runs on, a `Pool` from `std.pool`, not " + a_type(t));
            return;
        }
        if (!place_root(e)) {
            error(e->span, "a `parallel(pool) for` runs on a pool in a variable, which it only reads; make it with " +
                               q("let pool = Pool.new(4)") + ", and close it with " + q("pool.close()"));
        }
    }

    // `std.thread.Task`, or null when the program doesn't have `std.thread`, so nothing can
    // implement it.
    Item* task_iface() { return S_.task_iface; }

    // `Receiver<T>()`: a new queue, and the end that takes its messages.
    Type* receiver_call(Expr* e, Type* expected) {
        Expr* callee = e->callee;
        callee->ref = Ref::type;
        Type* t = nullptr;
        if (callee->parts->type_args.size() == 1) {
            Type* elem = resolve_type(callee->parts->type_args[0]);
            if (!is_bad(elem) && queue_elem(elem, callee->parts->type_args[0]->span)) t = T.receiver_of(elem);
        } else if (!callee->parts->type_args.empty()) {
            error(callee->span, "`Receiver` takes one generic argument, the type of its messages: `Receiver<i32>()`");
        } else if (expected && expected->kind == TypeKind::receiver) {
            t = expected;
        } else if (!expected || !is_bad(expected)) {
            error(e->span, "can't tell what this queue carries; give it, as in `Receiver<i32>()`, or give the variable a type");
        }
        check_args(e);
        if (!t) return T.error;
        if (!e->args.empty()) {
            error(e->args[0].span, "`Receiver<T>()` takes no arguments; the queue grows as messages come");
            return T.error;
        }
        callee->named_type = t;
        e->call = CallKind::construct;
        return t;
    }

    // `Thread.spawn(task)`: moves `task` to a new thread, which calls its `run`. It needs `unsafe`,
    // as the clock does (D88): what a thread does when depends on timing, which nothing in safe
    // Calx may (D49).
    Type* thread_static(Expr* e) {
        Expr* callee = e->callee;
        callee->lhs->ref = Ref::type;
        callee->lhs->named_type = T.thread;
        std::string_view m = text(callee->member);
        if (at_cursor(callee->member)) {
            complete_member(T.thread, true);
            check_args(e);
            return T.error;
        }
        if (m != "spawn") {
            error(callee->span, "`Thread` has no function " + q(m) + "; start a thread with `Thread.spawn(task)`");
            check_args(e);
            return T.error;
        }
        e->call = CallKind::builtin_method;
        e->bmethod = BMethod::thread_spawn;
        if (unsafe_depth_ == 0) {
            error(callee->span, "`Thread.spawn` starts a thread, whose timing nothing safe may depend on, so calling it needs `unsafe`");
        }
        unsafe_used_ = true;
        if (!callee->parts->type_args.empty()) error(callee->parts->type_args[0]->span, "`spawn` doesn't take generic arguments");
        if (e->args.size() != 1 || e->args[0].name || e->args[0].is_mut) {
            check_args(e);
            error(e->span, "`Thread.spawn` takes one argument, the task the thread runs, which moves to it");
            return T.error;
        }
        Expr* arg = e->args[0].value;
        Type* a = check(arg, nullptr);
        if (is_bad(a)) return T.error;
        Item* task = task_iface();
        if (!task || !satisfies(a, task)) {
            error(arg->span, name_of(a) + " doesn't implement `Task` from `std.thread`, whose `run` is what the thread does" +
                                 (a->kind == TypeKind::param ? "; give " + q(a->name) + " the bound `Task`" : std::string()));
            return T.error;
        }
        if (!is_send(a)) {
            error(arg->span, name_of(a) + " isn't `Send`, so it can't go to another thread" +
                                 (a->kind == TypeKind::param ? "; give " + q(a->name) + " the bound `Send`" : std::string()));
            return T.error;
        }
        if (!a->open) {
            Item* run = impl_fn(interface_member(task, n_run_), {a}, e->span);
            if (!run) return T.error;
            e->item = run;
        }
        return T.thread;
    }

    // `s.send(m)`, `s.share()` and `s.close()`; `r.next()`, `r.wait()`, `r.wait_for(ns)`,
    // `r.sender()`, `r.share()` and `r.close()`; and `t.join()`.
    Type* handle_method(Expr* e, Type* recv) {
        Expr* callee = e->callee;
        std::string_view m = text(callee->member);
        e->call = CallKind::builtin_method;
        BMethod b = BMethod::none;
        Type* result = T.unit;
        Type* arg = nullptr;  // the type of its one argument, if it takes one
        std::string hint;
        switch (recv->kind) {
            case TypeKind::sender:
                if (m == "send") b = BMethod::queue_send, arg = recv->elem;
                else if (m == "share") b = BMethod::queue_share, result = recv;
                else if (m == "close") b = BMethod::queue_close;
                else if (m == "next" || m == "wait" || m == "recv" || m == "receive") hint = "; the queue's `Receiver` takes its messages";
                else if (m == "clone") hint = "; make another end of the same queue with `share()`";
                break;
            case TypeKind::receiver:
                if (m == "next") b = BMethod::queue_next, result = T.optional_of(recv->elem);
                else if (m == "wait") b = BMethod::queue_wait, result = T.optional_of(recv->elem);
                else if (m == "wait_for") b = BMethod::queue_wait_for, result = T.optional_of(recv->elem), arg = T.u64;
                else if (m == "sender") b = BMethod::queue_sender, result = T.sender_of(recv->elem);
                else if (m == "share") b = BMethod::queue_share, result = recv;
                else if (m == "close") b = BMethod::queue_close;
                else if (m == "send") hint = "; send with a `Sender`, which `sender()` makes";
                else if (m == "recv" || m == "receive" || m == "try_recv" || m == "poll" || m == "take")
                    hint = "; take the next message with `next()`, or wait for one with `wait()`";
                break;
            default:
                if (m == "join") b = BMethod::thread_join;
                else if (m == "detach") hint = "; a `Thread` that's dropped carries on by itself";
                break;
        }
        if (b == BMethod::none) {
            error(callee->span, name_of(recv) + " has no method " + q(m) + hint);
            check_args(e);
            return T.error;
        }
        e->bmethod = b;
        if (!callee->parts->type_args.empty()) error(callee->parts->type_args[0]->span, q(m) + " doesn't take generic arguments");
        if (arg) {
            if (e->args.size() != 1 || e->args[0].name || e->args[0].is_mut) {
                check_args(e);
                error(e->span, q(m) + (b == BMethod::queue_wait_for ? " takes one argument, the most nanoseconds to wait, a `u64`"
                                                                   : " takes one argument, the message, which moves into the queue"));
                return T.error;
            }
            check(e->args[0].value, arg);
        } else {
            check_args(e);
            if (!e->args.empty()) {
                error(e->args[0].span, q(m) + " takes no arguments");
                return T.error;
            }
        }
        // Whether a message came in time depends on timing, as reading the clock does (D88).
        if (b == BMethod::queue_wait_for) {
            if (unsafe_depth_ == 0) {
                error(callee->span, "`wait_for` gives `none` once its time is up, which depends on timing, so calling it needs "
                                    "`unsafe`");
            }
            unsafe_used_ = true;
        }
        bool takes = b == BMethod::queue_next || b == BMethod::queue_wait || b == BMethod::queue_wait_for;
        if (!par_.empty() && (b == BMethod::queue_send || takes || b == BMethod::thread_join)) {
            error(callee->span, b == BMethod::thread_join
                                    ? "a thread can't be joined inside a `parallel for`, which would wait on timing"
                                    : "a queue can't be used inside a `parallel for`, since the order of the iterations' "
                                      "messages would depend on timing; send them after the loop");
            return result;
        }
        // Sending and taking change the queue, so the end is a variable that can change.
        if (b == BMethod::queue_send || takes) {
            if (Local* root = place_root(callee->lhs)) require_writable(callee->lhs, root, false);
            else error(callee->lhs->span, q(m) + " changes the queue, so call it on a variable");
        }
        return result;
    }

    // `Library.open(path)` (D123): loads a library that `calx build --lib` built, which then
    // shares the program's runtime. It needs `unsafe`, since loading the library runs its code,
    // which nothing here has checked.
    Type* library_static(Expr* e) {
        Expr* callee = e->callee;
        callee->lhs->ref = Ref::type;
        callee->lhs->named_type = T.library;
        std::string_view m = text(callee->member);
        if (at_cursor(callee->member)) {
            complete_member(T.library, true);
            check_args(e);
            return T.error;
        }
        if (m != "open") {
            error(callee->span, "`Library` has no function " + q(m) + "; open a library with `Library.open(path)`");
            check_args(e);
            return T.error;
        }
        e->call = CallKind::builtin_method;
        e->bmethod = BMethod::lib_open;
        if (unsafe_depth_ == 0) {
            error(callee->span, "`Library.open` runs code from outside the program, which Calx can't check, so calling it "
                                "needs `unsafe`");
        }
        unsafe_used_ = true;
        if (!callee->parts->type_args.empty()) error(callee->parts->type_args[0]->span, "`open` doesn't take generic arguments");
        if (e->args.size() != 1 || e->args[0].name || e->args[0].is_mut) {
            check_args(e);
            error(e->span, "`Library.open` takes one argument, the library's path");
            return T.error;
        }
        Type* a = check(e->args[0].value, nullptr);
        if (is_bad(a)) return T.error;
        if (a->kind != TypeKind::str && a->kind != TypeKind::string) {
            error(e->args[0].value->span, "`Library.open` takes the path as a `str` or a `String`, not " + a_type(a));
            return T.error;
        }
        return result_of(T.library, T.string);
    }

    // `lib.find<F>(name)`, `lib.has(name)` and `lib.close()` (D123). `find` gives the function the
    // library exports as `name` if it has the type `F`, all the way down: a struct in it must have
    // the same fields in both builds. It's safe, since a library stays loaded while anything could
    // hold a function from it: only `close`, which needs `unsafe`, unloads one.
    Type* library_method(Expr* e, Type* expected) {
        Expr* callee = e->callee;
        std::string_view m = text(callee->member);
        e->call = CallKind::builtin_method;
        BMethod b = BMethod::none;
        std::string hint;
        if (m == "find") b = BMethod::lib_find;
        else if (m == "has") b = BMethod::lib_has;
        else if (m == "close") b = BMethod::lib_close;
        else if (m == "get" || m == "symbol" || m == "lookup" || m == "function") {
            hint = "; find an exported function with `find<fn(...)>(name)`";
        } else if (m == "unload" || m == "free") {
            hint = "; unload it with `close()`";
        }
        if (b == BMethod::none) {
            error(callee->span, "`Library` has no method " + q(m) + hint);
            check_args(e);
            return T.error;
        }
        e->bmethod = b;
        Type* f = nullptr;
        if (b == BMethod::lib_find) {
            if (callee->parts->type_args.size() == 1) {
                f = resolve_type(callee->parts->type_args[0]);
                if (!is_bad(f) && f->kind != TypeKind::fn_) {
                    error(callee->parts->type_args[0]->span, "`find` gives a function, so what it finds is a `fn(...)`, not " +
                                                         a_type(f));
                    f = T.error;
                }
            } else if (callee->parts->type_args.size() > 1) {
                error(callee->parts->type_args[1]->span, "`find` takes one generic argument, the function's type: "
                                                  "`find<fn(i32) -> i32>(name)`");
                f = T.error;
            } else if (expected && expected->kind == TypeKind::fn_) {
                f = expected;
            } else if (expected && expected->is_result && ok_type(expected)->kind == TypeKind::fn_) {
                f = ok_type(expected);
            } else {
                error(callee->span, "can't tell what type of function to find; give it, as in "
                                    "`find<fn(i32) -> i32>(name)`, or give the variable a type");
                f = T.error;
            }
            if (!is_bad(f) && f->open) {
                error(callee->span, "the type `find` looks for has to be known here, so it can't mention a generic "
                                    "parameter");
                f = T.error;
            }
            if (!is_bad(f) && f->c_abi) {
                error(callee->span, "`find` gives a function the library exports with `@export`, a Calx function, not " +
                                        a_type(f) + "; a C function's address comes from C, as a pointer, and `to_fn` makes it one");
                f = T.error;
            }
        } else if (!callee->parts->type_args.empty()) {
            error(callee->parts->type_args[0]->span, q(m) + " doesn't take generic arguments");
        }
        if (b == BMethod::lib_close) {
            check_args(e);
            if (!e->args.empty()) {
                error(e->args[0].span, "`close` takes no arguments");
                return T.error;
            }
            if (unsafe_depth_ == 0) {
                error(callee->span, "`close` unloads the library, after which a function found in it would call nothing, "
                                    "so it needs `unsafe`");
            }
            unsafe_used_ = true;
            return T.unit;
        }
        if (e->args.size() != 1 || e->args[0].name || e->args[0].is_mut) {
            check_args(e);
            error(e->span, q(m) + " takes one argument, the name the library exports the function as");
            return T.error;
        }
        Type* a = check(e->args[0].value, nullptr);
        if (is_bad(a)) return T.error;
        if (a->kind != TypeKind::str && a->kind != TypeKind::string) {
            error(e->args[0].value->span, q(m) + " takes the name as a `str` or a `String`, not " + a_type(a));
            return T.error;
        }
        if (b == BMethod::lib_has) return T.bool_;
        if (is_bad(f)) return T.error;
        return result_of(f, T.string);
    }

    // `Box(v)` and `Box<T>(v)`: a box holding `v`. It's a list of that one value in memory, so the
    // call becomes the list `[v]` of the box's type. `Shared(v)` too, with `shared`, which the
    // emitter gives the count of its owners.
    Type* box_call(Expr* e, Type* expected, bool shared) {
        Expr* callee = e->callee;
        callee->ref = Ref::type;
        const char* word = shared ? "`Shared`" : "`Box`";
        Type* want = expected && expected->kind == TypeKind::list && expected->boxed && expected->shared == shared ? expected->elem : nullptr;
        if (callee->parts->type_args.size() == 1) {
            want = resolve_type(callee->parts->type_args[0]);
            if (is_bad(want)) {
                check_args(e);
                return T.error;
            }
        } else if (!callee->parts->type_args.empty()) {
            error(callee->span, std::string(word) + " takes one generic argument, the type of the value it holds: " +
                                    (shared ? "`Shared<Config>(c)`" : "`Box<Node>(n)`"));
            check_args(e);
            return T.error;
        }
        if (e->args.size() != 1 || e->args[0].name || e->args[0].is_mut) {
            error(e->span, std::string(word) + " takes one value, the one it holds: " + (shared ? "`Shared(c)`" : "`Box(n)`"));
            check_args(e);
            return T.error;
        }
        Expr* value = e->args[0].value;
        Type* t = check(value, want);
        if (is_bad(t)) return T.error;
        if (t->kind == TypeKind::never) {
            if (!want) return T.error;
            t = want;
        }
        if (shared ? !shared_elem(t, value->span) : !box_elem(t, value->span)) return T.error;
        Type* box = shared ? T.shared_of(t) : T.box_of(t);
        callee->named_type = box;
        std::vector<Expr*> one{value};
        e->kind = ExprKind::array_lit;
        e->add(ctx_.arena).elems = ctx_.arena.copy(one);
        if (e->parts->repeat) e->add(ctx_.arena).repeat = nullptr;
        e->is_const = false;
        return box;
    }

    // Whether a box can hold `elem`.
    bool box_elem(Type* elem, Span span) {
        if (elem->kind == TypeKind::unit || elem->kind == TypeKind::never) {
            error(span, "a box can't hold " + name_of(elem));
            return false;
        }
        return true;
    }

    // Whether a `Shared` can hold `elem`: what a box can, which threads can read at once, so it
    // must be `Send`.
    bool shared_elem(Type* elem, Span span) {
        if (elem->kind == TypeKind::unit || elem->kind == TypeKind::never) {
            error(span, "a `Shared` can't hold " + name_of(elem));
            return false;
        }
        if (elem->kind == TypeKind::param && !elem->send_bound) {
            error(span, "a `Shared` holds only what's `Send`, so " + name_of(elem) + " needs the bound: " +
                            q(std::string(elem->name) + ": Send"));
            return false;
        }
        if (!is_send(elem)) {
            error(span, "a `Shared` can't hold " + name_of(elem) +
                            ", which isn't `Send`: every thread with a copy reads the one value, so it can't be or hold a pointer, an arena list, or a parameter without the bound `Send`");
            return false;
        }
        return true;
    }

    // How messages name a box: `Box` or `Shared`.
    static std::string box_word(const Type* t) { return t->shared ? "`Shared`" : "`Box`"; }

    // `PriorityQueue<i32>()`: an empty queue, from the generic argument or the type expected (D113).
    Type* heap_call(Expr* e, Type* expected) {
        Expr* callee = e->callee;
        callee->ref = Ref::type;
        Type* t = nullptr;
        if (callee->parts->type_args.size() == 1) {
            Type* elem = resolve_type(callee->parts->type_args[0]);
            if (is_bad(elem) || !heap_elem(elem, callee->parts->type_args[0]->span)) return T.error;
            t = T.heap_of(elem);
        } else if (!callee->parts->type_args.empty()) {
            error(callee->span, "`PriorityQueue` takes one generic argument, the type of its elements: `PriorityQueue<i32>()`");
            return T.error;
        } else if (expected && expected->kind == TypeKind::list && expected->heap) {
            t = expected;
        } else {
            check_args(e);
            if (expected && is_bad(expected)) return T.error;
            error(e->span, "can't tell what this queue holds; give it, as in `PriorityQueue<i32>()`, or give the variable a type");
            return T.error;
        }
        check_args(e);
        if (!e->args.empty()) {
            // Java's `new PriorityQueue<>(n, comparator)`.
            error(e->args[0].span, "`PriorityQueue<T>()` takes no arguments, since its elements go in their `Order`; elements "
                                   "that go in another order are of a type with that `Order`, and `reserve(n)` makes room");
            return T.error;
        }
        callee->named_type = t;
        e->call = CallKind::construct;
        e->is_const = true;
        return t;
    }

    // D114: what's in an arena is freed with it, all at once, so it must own no memory of its own.
    bool arena_elem(Type* elem, Span span) {
        if (elem->kind == TypeKind::unit || elem->kind == TypeKind::never) {
            error(span, "an arena list can't hold " + name_of(elem));
            return false;
        }
        if (!is_copy(elem) && !is_bad(elem)) {
            error(span, "an arena list holds only `Copy` elements, since an arena frees everything at once without "
                        "dropping anything, and " + name_of(elem) + " owns memory; use a `List`");
            return false;
        }
        return true;
    }

    // Whether a queue can hold `elem`. One without `Order` is reported, but the queue is still
    // its type, so what's done to it isn't reported again.
    bool heap_elem(Type* elem, Span span) {
        if (elem->kind == TypeKind::unit || elem->kind == TypeKind::never) {
            error(span, "a queue can't hold " + name_of(elem));
            return false;
        }
        if (!orderable(elem)) {
            error(span, name_of(elem) + " can't be in a `PriorityQueue`, since it has no `Order`" + lacking(elem, p_order));
        }
        return true;
    }

    // What a queue calls a method of Java's `PriorityQueue` (D113).
    static std::string heap_hint(std::string_view m) {
        if (m == "add" || m == "offer") return "; Java's `" + std::string(m) + "` is `push`";
        if (m == "poll") return "; Java's `poll` is `pop`";
        if (m == "element") return "; Java's `element` is `peek`";
        if (m == "size") return "; Java's `size` is `len`";
        if (m == "remove_if" || m == "removeIf" || m == "retain") {
            return "; mark the elements in a loop over the queue, then take them out with `remove_marked(marks)`";
        }
        if (m == "first") return "; the least element is `peek`";
        return "";
    }

    // What a deque calls a method of Java's `ArrayDeque` or Rust's `VecDeque` (D110).
    // A loop adaptor anywhere but what a `for` loop goes over (CLX-101).
    static std::string loop_hint(std::string_view m) {
        if (m == "enumerate") return "; `enumerate` is only what a `for` loop goes over, as in `for (i, x) in xs.enumerate()`";
        if (m == "zip") return "; `zip` is only what a `for` loop goes over, as in `for (a, b) in xs.zip(ys)`";
        if (m == "rev") return "; `rev` is only what a `for` loop goes over, as in `for x in xs.rev()`";
        return "";
    }

    // What text calls a method of Python's `str`, Rust's, Java's or JavaScript's (CLX-285).
    static std::string text_hint(std::string_view m, bool str_recv) {
        static const std::pair<std::string_view, std::string_view> names[] = {
            {"lower", "to_lower_root"},        {"to_lower", "to_lower_root"},     {"to_lowercase", "to_lower_root"},
            {"toLowerCase", "to_lower_root"},  {"lowercase", "to_lower_root"},    {"casefold", "to_lower_root"},
            {"upper", "to_upper_root"},        {"to_upper", "to_upper_root"},     {"to_uppercase", "to_upper_root"},
            {"toUpperCase", "to_upper_root"},  {"uppercase", "to_upper_root"},    {"strip", "trim"},
            {"lstrip", "trim_start"},          {"rstrip", "trim_end"},            {"trim_left", "trim_start"},
            {"trim_right", "trim_end"},        {"trimStart", "trim_start"},       {"trimEnd", "trim_end"},
            {"startswith", "starts_with"},     {"startsWith", "starts_with"},     {"endswith", "ends_with"},
            {"endsWith", "ends_with"},         {"removeprefix", "trim_prefix"},   {"strip_prefix", "trim_prefix"},
            {"removesuffix", "trim_suffix"},   {"strip_suffix", "trim_suffix"},   {"index", "find"},
            {"indexOf", "find"},               {"rfind", "find_last"},            {"rindex", "find_last"},
            {"lastIndexOf", "find_last"},      {"splitlines", "lines"},           {"includes", "contains"},
            {"isEmpty", "is_empty"},           {"length", "len"},                 {"size", "len"},
            {"encode", "to_bytes"},            {"as_bytes", "to_bytes"},          {"getBytes", "to_bytes"},
            {"rjust", "pad_start"},            {"padStart", "pad_start"},         {"ljust", "pad_end"},
            {"padEnd", "pad_end"},             {"partition", "split_once"},
        };
        if (m == "slice" || m == "substring" || m == "substr") return "; a part of text is `s[a..b]`, from byte `a` up to `b`";
        if (m == "to_string" || m == "toString" || m == "to_owned") {
            return str_recv ? "; a `String` of a `str` is `String(s)`" : "; a copy of a `String` is `copy()`";
        }
        for (const auto& [other, calx] : names) {
            if (m == other) {
                if (calx == "to_lower_root" || calx == "to_upper_root") {
                    return "; write `" + std::string(calx) + "()`, which changes the case as Java's `" +
                           (calx == "to_lower_root" ? "toLowerCase" : "toUpperCase") + "(Locale.ROOT)` does";
                }
                return "; text's is `" + std::string(calx) + "`";
            }
        }
        return "";
    }

    // Rust's and other languages' conversion methods, which Calx writes as functions of the type
    // converted to (CLX-285): `x.to_f64()` is `f64(x)` where every value converts exactly, and
    // otherwise names what to do with the ones that don't.
    std::string conversion_hint(Type* recv, std::string_view m) {
        std::size_t under = m.find('_');
        if (under == std::string_view::npos) return "";
        std::string_view verb = m.substr(0, under), rest = m.substr(under + 1);
        if (verb != "to" && verb != "as" && verb != "into") return "";
        std::string t(rest.substr(0, rest.find('_')));
        Type* to = T.primitive(t);
        if (!to || !(is_int(to) || is_float(to)) || to == recv) return "";
        std::string pre = "; write `" + t;
        if (exact_conversion(recv, to)) return pre + "(x)`, which converts exactly";
        if (is_float(to)) return pre + ".nearest(x)`, which rounds to the nearest " + t;
        if (is_float(recv)) {
            if (t == "i32" || t == "i64") return pre + ".saturate(x)`, which drops the fraction and clamps, as Java's cast does";
            return "; write `i64.saturate(x)`, which drops the fraction and clamps, then `" + t + ".try_from` or `" + t + ".wrap` of that";
        }
        return pre + ".wrap(x)` to keep the low bits, or `" + t + ".try_from(x)`, which is `none` if it doesn't fit";
    }

    static std::string slot_hint(std::string_view m) {
        if (m == "push" || m == "add" || m == "put") return "; a slot map's is `insert`, which gives the handle of the value";
        if (m == "keys") return "; a slot map's keys are its handles, from `handles()`";
        if (m == "values") return "; go over the values with " + q("for v in m");
        if (m == "size" || m == "length") return "; a slot map's is `len`";
        return "";
    }

    static std::string deque_hint(std::string_view m) {
        if (m == "push") return "; a deque adds at either end, with `push_last`, or `push_first`, which is Java's `push`";
        if (m == "pop") return "; a deque takes from either end, with `pop_last`, or `pop_first`, which is Java's `pop`";
        static const std::pair<std::string_view, std::string_view> names[] = {
            {"add", "push_last"},       {"addLast", "push_last"},     {"offer", "push_last"},      {"offerLast", "push_last"},
            {"push_back", "push_last"}, {"addFirst", "push_first"},   {"offerFirst", "push_first"}, {"push_front", "push_first"},
            {"poll", "pop_first"},      {"pollFirst", "pop_first"},   {"remove", "pop_first"},     {"removeFirst", "pop_first"},
            {"pop_front", "pop_first"}, {"pollLast", "pop_last"},     {"removeLast", "pop_last"},  {"pop_back", "pop_last"},
            {"peek", "first"},          {"peekFirst", "first"},       {"getFirst", "first"},       {"element", "first"},
            {"front", "first"},         {"peekLast", "last"},         {"getLast", "last"},         {"back", "last"},
            {"size", "len"},
        };
        for (const auto& [java, calx] : names) {
            if (m == java) return "; a deque's is `" + std::string(calx) + "`";
        }
        return "";
    }

    // `m.find(k)`, only as what `if let`, `while let` or `let ... else` matches: the key's value
    // where it is, or `none` when the key isn't there, found with one lookup (CLX-228). The names
    // bound are views of the value, `mut` ones with `= mut m.find(k)`, and hold the map as a
    // view of a part of it would. It becomes `m[k]` marked `map_find`, so it's a place in the map.
    Type* find_method(Expr* e, Type* recv, Type* look) {
        bool one_key = e->args.size() == 1 && !e->args[0].name && !e->args[0].is_mut;
        bool presence = one_key && find_test_ && find_test_->call == e;
        if (e != find_at_ && !presence) {
            error(e->callee->span, "`find` gives a view of the value where it is, so it's what `if let`, `while let` or "
                                   "`let ... else` matches: " + q("if let v = m.find(key) { ... }") +
                                   (is_copy(recv->elem) ? "; `get` gives a copy" : ""));
            check_args(e);
            return T.error;
        }
        if (!one_key) {
            error(e->span, "`find` takes one argument, the key");
            check_args(e);
            return T.error;
        }
        if (presence) {
            Expr* receiver = e->callee->lhs;
            std::string map = span_source(receiver->span);
            std::string key = span_source(e->args[0].span);
            // A grouped receiver's span omits the outer parentheses. A field of
            // a grouped variable can start inside them, as in (holder).items.
            if (map.size() > 40 || map.find('\n') != std::string::npos ||
                std::count(map.begin(), map.end(), '(') != std::count(map.begin(), map.end(), ')')) {
                map = place_root(receiver) ? place_text(receiver) : "map";
            } else if (receiver->parens) {
                map = "(" + map + ")";
            }
            if (key.size() > 40 || key.find('\n') != std::string::npos) key = "key";
            std::string test = (find_test_->op == Op::eq ? "not " : "") + map + ".contains(" + key + ")";
            error(e->callee->span, "`find` gives a view. To test for the key, use " + q(test));
            find_test_->reported = true;
        } else if (!place_root(e->callee->lhs)) {
            error(e->callee->lhs->span, "`find` looks in a map in a variable or a part of one, which the names hold; put "
                                        "the map in a variable first");
            check_args(e);
            return T.error;
        }
        Expr* key = e->args[0].value;
        Type* kt = check(key, look);
        if (!look && !is_bad(kt) && kt->kind != TypeKind::str && kt->kind != TypeKind::string) {
            error(key->span, "a `String` key is looked up with a `str` or a `String`, not " + a_type(kt));
        }
        if (presence) return T.error;
        e->kind = ExprKind::index;
        e->call = CallKind::none;
        e->lhs = e->callee->lhs;
        e->rhs = key;
        e->map_find = true;
        return T.optional_of(recv->elem);
    }

    // `m.range(a..b)`, only as what a `for` loop goes over: the keys from `a` up to but not
    // including `b`, or to `b` with `a..=b`, and from the least or to the greatest when an end is
    // left out (D112). The ends are looked up as keys are.
    // `m.values()`, only as what a `for` loop goes over: the map's values, without their keys,
    // which `for v in mut m.values()` changes where they are (CLX-71).
    Type* values_method(Expr* e, Type* recv) {
        e->call = CallKind::builtin_method;
        e->bmethod = BMethod::values;
        check_args(e);
        if (e != for_iter_) {
            error(e->callee->span, "`values` goes over a map's values in a `for` loop: " + q("for v in m.values()") +
                                       ", or " + q("for v in mut m.values()") + " to change them");
            return T.error;
        }
        if (!e->args.empty()) {
            error(e->span, "`values` takes no arguments");
            return T.error;
        }
        return recv;
    }

    Type* range_method(Expr* e, Type* recv, Type* look) {
        e->call = CallKind::builtin_method;
        e->bmethod = BMethod::range;
        if (e != for_iter_) {
            error(e->callee->span, "`range` goes over the keys in a `for` loop: " +
                                       q(recv->kind == TypeKind::map ? "for (k, v) in m.range(a..b)" : "for k in s.range(a..b)"));
            for (Arg& a : e->args) {
                if (a.value->kind != ExprKind::range) {
                    check(a.value, nullptr);
                    continue;
                }
                if (a.value->lhs) check(a.value->lhs, look);
                if (a.value->rhs) check(a.value->rhs, look);
                a.value->type = look;
            }
            return T.error;
        }
        if (e->args.size() != 1 || e->args[0].value->kind != ExprKind::range || e->args[0].name || e->args[0].is_mut) {
            error(e->span, "`range` takes a range of keys: `a..b`, `a..=b`, `a..`, `..b` or `..=b`");
            for (Arg& a : e->args) {
                if (a.value->kind != ExprKind::range) check(a.value, nullptr);
            }
            return T.error;
        }
        Expr* r = e->args[0].value;
        bool bad = false;
        if (r->lhs) bad = is_bad(check(r->lhs, look)) || bad;
        if (r->rhs) bad = is_bad(check(r->rhs, look)) || bad;
        if (!r->rhs && r->inclusive) {
            error(r->span, "`..=` needs the key it goes up to");
            bad = true;
        }
        r->type = look;
        return bad ? T.error : recv;
    }

    bool is_map_name(Name n) const {
        return n == n_Map_ || n == n_JavaHashMap_ || n == n_OpenHashMap_ || n == n_LinkedMap_ || n == n_SortedMap_;
    }
    bool is_table_name(Name n) const {
        return is_map_name(n) || n == n_Set_ || n == n_JavaHashSet_ || n == n_OpenHashSet_ || n == n_LinkedSet_ || n == n_SortedSet_;
    }
    TableKind table_kind(Name n) const {
        if (n == n_JavaHashMap_ || n == n_JavaHashSet_) return TableKind::java;
        if (n == n_OpenHashMap_ || n == n_OpenHashSet_) return TableKind::fastutil;
        if (n == n_LinkedMap_ || n == n_LinkedSet_) return TableKind::linked;
        if (n == n_SortedMap_ || n == n_SortedSet_) return TableKind::sorted;
        return TableKind::native;
    }
    static std::string table_suffix(const Type* t) {
        switch (t->table) {
            case TableKind::java: return "_j";
            case TableKind::fastutil: return "_o";
            case TableKind::linked: return "_l";
            case TableKind::sorted: return "_s";
            default: return "_";
        }
    }

    // `Map<String, i32>()` and `Set<i32>()`: an empty map or set, from the generic arguments or the
    // type expected. It allocates nothing until something goes in. `JavaHashMap<K, V>(n)` is
    // Java's `new HashMap<>(n)`, whose first table has room for `n` (D105), and
    // `OpenHashMap<K, V>(n, f)` is fastutil's constructor, for `n` keys at the load factor `f` (D107).
    // A linked table's order doesn't depend on its size, so it takes nothing (D109).
    Type* table_call(Expr* e, Type* expected, bool map, TableKind table) {
        Expr* callee = e->callee;
        callee->ref = Ref::type;
        TypeKind kind = map ? TypeKind::map : TypeKind::set;
        bool java = table == TableKind::java, open = table == TableKind::fastutil;
        bool linked = table == TableKind::linked;
        std::string name = java                         ? (map ? "JavaHashMap" : "JavaHashSet")
                           : open                       ? (map ? "OpenHashMap" : "OpenHashSet")
                           : linked                     ? (map ? "LinkedMap" : "LinkedSet")
                           : table == TableKind::sorted ? (map ? "SortedMap" : "SortedSet")
                           : map                        ? "Map"
                                                        : "Set";
        std::string example = name + (map ? "<String, i32>()" : "<i32>()");
        Type* t = nullptr;
        std::size_t want = map ? 2 : 1;
        if (callee->parts->type_args.size() == want) {
            std::vector<Type*> args;
            for (TypeExpr* a : callee->parts->type_args) {
                Type* x = resolve_type(a);
                if (is_bad(x)) return T.error;
                args.push_back(x);
            }
            check_key(args[0], callee->parts->type_args[0]->span, table);
            t = map ? T.map_of(args[0], args[1], table) : T.set_of(args[0], table);
        } else if (!callee->parts->type_args.empty()) {
            error(callee->span, map ? q(name) + " takes two generic arguments, the types of its keys and values: " + q(example)
                                    : q(name) + " takes one generic argument, the type of its values: " + q(example));
            return T.error;
        } else if (expected && expected->kind == kind && expected->table == table) {
            t = expected;
        } else {
            if (expected && is_bad(expected)) return T.error;
            error(e->span, std::string("can't tell what this ") + (map ? "map" : "set") + " holds; give it, as in " + q(example) +
                               ", or give the variable a type");
            return T.error;
        }
        if ((java && e->args.size() == 1) || (open && e->args.size() <= 2 && !e->args.empty())) {
            // Java's initial capacity, which sets the size of the first table, and fastutil's
            // expected size and load factor.
            for (std::size_t i = 0; i < e->args.size(); i++) {
                Arg& a = e->args[i];
                if (a.name || a.is_mut) error(a.span, "this argument can't be named or `mut`");
                check(a.value, i == 0 ? T.usize : T.f32);
            }
        } else {
            check_args(e);
            if (!e->args.empty()) {
                error(e->args[0].span, java ? q(name + "<...>()") + " takes at most one argument, the capacity Java's " +
                                                  (map ? "`new HashMap<>(n)`" : "`new HashSet<>(n)`") + " starts with"
                                       : open ? q(name + "<...>()") + " takes at most two arguments, the expected size and the load factor, as fastutil's constructor does"
                                       : linked ? q(name + "<...>()") + " takes no arguments, since how big a table starts doesn't change "
                                                  "the order of its keys; make room with `reserve(n)`"
                                       // Java's `new TreeMap<>(comparator)`.
                                       : table == TableKind::sorted
                                           ? q(name + "<...>()") + " takes no arguments, since its keys go in their `Order`; keys that go in "
                                                                   "another order are of a type with that `Order`"
                                           : q(name + "<...>()") + " takes no arguments; add to it with `insert`");
                return T.error;
            }
        }
        callee->named_type = t;
        e->call = CallKind::construct;
        e->is_const = true;
        for (Arg& a : e->args) e->is_const = e->is_const && a.value->is_const;
        return t;
    }

    // `String()` is empty, and `String(s)` is the `str` as a `String`.
    Type* string_call(Expr* e) {
        if (e->args.empty()) {
            e->call = CallKind::construct;
            e->is_const = true;
            return T.string;
        }
        Expr* a = single_arg(e, "`String(...)`");
        if (!a) return T.error;
        e->call = CallKind::convert;
        e->conv = Conv::exact;
        e->named_type = T.string;
        if (a->kind == ExprKind::string_lit && !a->parts->interpolations.empty()) {
            if (check(a, nullptr) == T.string) {
                error(a->span, "remove the surrounding " + q(path_text(e->callee->path) + "(...)") +
                                   " because interpolation already produces a `String`");
            }
            return T.error;
        }
        Type* from = check(a, T.str);
        return is_bad(from) ? T.error : T.string;
    }

    // `a.cmp(b)`: whether `a` is less than, equal to or greater than `b`, as an `Ordering` (D96).
    Type* cmp_call(Expr* e, Type* recv) {
        e->call = CallKind::builtin_method;
        e->bmethod = BMethod::cmp;
        if (e->args.size() != 1) {
            error(e->span, "`cmp` takes one argument, the value to compare with");
            check_args(e);
            return T.error;
        }
        Arg& a = e->args[0];
        if (a.name || a.is_mut) error(a.span, "this argument can't be named or `mut`");
        Type* at = check(a.value, recv);
        if (is_bad(recv) || is_bad(at)) return T.error;
        if (!orderable(recv)) {
            error(e->callee->span, "values of type " + name_of(recv) + " can't be compared with `cmp`" + lacking(recv, p_order));
            return T.error;
        }
        return ordering_type();
    }

    // `x.java_hash()`: Java's `hashCode` of the value, built in or written with `impl JavaHash`,
    // and on a float `Float.hashCode` or `Double.hashCode`, for a `java_hash` that adds one up.
    Type* java_hash_call(Expr* e, Type* recv) {
        e->call = CallKind::builtin_method;
        e->bmethod = BMethod::java_hash;
        check_args(e);
        if (!e->args.empty()) {
            error(e->span, "`java_hash` takes no arguments");
            return T.error;
        }
        if (is_bad(recv)) return T.error;
        if (recv->kind != TypeKind::float_ && !java_hashable(recv)) {
            error(e->callee->span, name_of(recv) + " has no `java_hash`, since it has no `JavaHash`" + lacking(recv, p_java_hash));
            return T.error;
        }
        return T.i32;
    }

    // `Ordering`, what `cmp` gives: a built-in enum whose variants, `Less`, `Equal` and `Greater`,
    // are in that order, so it has `Order` too.
    Item* ordering_item(bool mark = true) {
        if (mark && !S_.ordering_used.load(std::memory_order_relaxed)) {
            S_.ordering_used.store(true, std::memory_order_relaxed);
        }
        if (ordering_item_) return ordering_item_;
        Item* it = ctx_.arena.make<Item>();
        it->kind = ItemKind::enum_;
        it->name = n_Ordering_;
        it->is_pub = true;
        it->used = true;
        std::vector<VariantDecl> vs(3);
        const char* const names[] = {"Less", "Equal", "Greater"};
        for (std::size_t i = 0; i < 3; i++) {
            vs[i].name = ctx_.names.intern(names[i]);
            vs[i].tag = i;
        }
        it->variants = ctx_.arena.copy(vs);
        Type* t = T.make_enum(it, "Ordering");
        t->repr = T.u8;
        it->declared = t;
        it->resolved = true;
        it->c_name = unique_c_name("cx_Ordering");
        ordering_item_ = it;
        return it;
    }

    Type* ordering_type() { return ordering_item()->declared; }

    // `x.copy()`: a copy of a value that owns memory, with memory of its own (D76).
    Type* copy_call(Expr* e, Type* recv) {
        e->call = CallKind::builtin_method;
        e->bmethod = BMethod::copy;
        check_args(e);
        if (!e->args.empty()) {
            error(e->span, "`copy` takes no arguments");
            return T.error;
        }
        if (is_bad(recv)) return T.error;
        if (is_copy(recv) && recv->kind != TypeKind::param && !instance_mode_) {
            error(e->callee->span, name_of(recv) + " is `Copy`, so use it as it is; `.copy()` is for values that own memory");
            return T.error;
        }
        if (recv->arena_list) {
            error(e->callee->span, "an `ArenaList` can't be copied, since a copy couldn't hold the arena too; make a `List` "
                                   "of its elements with `to_list()`");
            return T.error;
        }
        if (const Type* h = handle_inside(recv)) {
            error(e->callee->span, name_of(recv) + " can't be copied" + (h == recv ? "" : ", since it holds " + name_of(h)) +
                                       (h->kind == TypeKind::thread    ? "; a thread is joined once, by whatever holds it"
                                        : h->kind == TypeKind::library ? "; a library is closed once, by whatever holds it"
                                        : h->kind == TypeKind::struct_ ? "; it's `@handle`, which stands for something of the "
                                                                         "system's that's let go once, by whatever holds it"
                                                                       : "; make another end of the same queue with `share()`"));
            return T.error;
        }
        return recv;
    }

    // A map's or a set's key argument: a `String` key is looked up with a `str` or a `String`, so
    // looking one up never makes a `String`. `nullptr` stands for either, as for text.
    static Type* lookup_key(const Type* table) {
        Type* k = table->kind == TypeKind::map ? table->key : table->elem;
        return k->kind == TypeKind::string ? nullptr : k;
    }

    // Whether a call on a value of `t` reaches a method named `m`: one of its impls' or its
    // interfaces', or one of its own, as `builtin_method` and `prim_method` read them.
    bool has_method(Type* t, Name m) {
        if (is_bad(t)) return false;
        Member mem = lookup(t, m);
        if (mem.fn) {
            return !mem.ambiguous && mem.fn->is_method && member_visible(mem) && prop_of(mem.iface) < 0 &&
                   operator_of(mem.iface) < 0 && !indexing(mem.iface);
        }
        std::string_view n = text(m);
        switch (t->kind) {
            case TypeKind::string:
                return own_name(T.str, n) != nullptr || n == "push" || n == "push_str" || n == "clear" || n == "reserve" ||
                       n == "truncate";
            case TypeKind::str: case TypeKind::list: case TypeKind::array: return own_name(t, n) != nullptr;
            case TypeKind::int_: case TypeKind::float_: {
                int args = 0;
                Type* arg_type = nullptr;
                return prim_of(t, n, args, arg_type) != PrimMethod::none;
            }
            default: return false;
        }
    }

    // A value of `t` for `??` to give when there's none, as an optional's errors write it.
    static std::string default_text(const Type* t) {
        switch (t->kind) {
            case TypeKind::string: return "String()";
            case TypeKind::str: return "\"\"";
            case TypeKind::int_: return "0";
            case TypeKind::float_: return "0.0";
            case TypeKind::bool_: return "false";
            case TypeKind::list:
                if (t->arena_list || t->boxed || t->shared || t->heap) return "...";
                return std::string(t->name) + "()";
            case TypeKind::map: case TypeKind::set:
                return t->table == TableKind::native ? std::string(t->name) + "()" : "...";
            default: return "...";
        }
    }

    // A call on an optional of a method it hasn't, or of one of its own, `take`, `replace` or
    // `map`, that the arguments don't fit, when the value's type has a method of that name: the
    // slip is calling it on the optional, so the error says to take the value out first (CLX-492,
    // CLX-461). `own` is what the optional's own method takes, or empty when it has none. False,
    // with nothing said, when the value's type has no such method either.
    bool optional_slip(Expr* e, Type* recv, std::string_view own) {
        Name m = e->callee->member;
        Type* inner = recv->elem;
        if (!has_method(inner, m)) return false;
        if (Item* f = lookup(inner, m).fn) use_item(f);  // so it isn't "never used" on top of this
        Expr* lhs = e->callee->lhs;
        // The optional as written, if it's short, as in `page ?? String()`.
        std::string r = span_source(lhs->span);
        if (r.size() > 40 || r.find('\n') != std::string::npos) r = place_text(lhs);
        bool place = lhs->kind == ExprKind::name || lhs->kind == ExprKind::self || lhs->kind == ExprKind::field ||
                     lhs->kind == ExprKind::index;
        std::string method(text(m));
        std::string msg = (place ? q(r) + " is " : std::string("this is ")) + a_type(recv);
        msg += own.empty() ? ", which has no method " + q(method)
                           : ", and " + q(std::string(recv->name) + "." + method) + " takes " + std::string(own);
        // A `let` of its own takes the value out where it's declared; anything else, into a name.
        const Local* l = lhs->kind == ExprKind::name && lhs->ref == Ref::local ? lhs->local : nullptr;
        bool declared = l && !l->is_param && !l->is_var && !l->is_loop_var && !l->is_part_view;
        msg += "; for " + q(std::string(inner->name) + "." + method) + ", take the value out first: " +
               q(r + " ?? " + default_text(inner)) + ", " +
               q(declared ? "let " + r + " = ... else { ... }" : "let x = " + r + " else { ... }") + " or " +
               q(r + "?." + method + (e->args.empty() ? "()" : "(...)"));
        error(own.empty() ? e->callee->span : e->span, msg);
        check_args(e);
        return true;
    }

    // The methods of `String`, `List<T>`, `Map<K, V>` and `Set<T>`.
    Type* builtin_method(Expr* e, Type* recv) {
        std::string_view m = text(e->callee->member);
        e->call = CallKind::builtin_method;
        BMethod b = BMethod::none;
        bool changes = false;
        std::vector<Type*> params;
        Type* result = T.unit;
        bool needs_unsafe = false;
        if (recv->kind == TypeKind::optional) {
            // How a value leaves a place it can't move out of, such as a field of a `mut` view or
            // an element of a list: `take` gives it and leaves `none`, and `replace` gives it and
            // leaves another.
            if (m == "take") b = BMethod::take, changes = true, result = recv;
            else if (m == "replace") b = BMethod::replace, changes = true, params = {recv->elem}, result = recv;
            else if (m == "map") return optional_map(e, recv);
        } else if (recv->kind == TypeKind::string || recv->kind == TypeKind::str) {
            bool owned = recv->kind == TypeKind::string;
            if (m == "len") b = BMethod::len, result = T.usize;
            else if (m == "is_empty") b = BMethod::is_empty, result = T.bool_;
            else if (m == "byte_at") b = BMethod::byte_at, params = {T.usize}, result = T.u8;
            else if (m == "as_ptr") b = BMethod::as_ptr, result = T.pointer_of(T.u8, true);
            else if (m == "contains") b = BMethod::contains, params = {nullptr}, result = T.bool_;
            else if (m == "starts_with") b = BMethod::starts_with, params = {nullptr}, result = T.bool_;
            else if (m == "ends_with") b = BMethod::ends_with, params = {nullptr}, result = T.bool_;
            else if (m == "utf16_len") b = BMethod::utf16_len, result = T.usize;
            else if (m == "to_lower_root") b = BMethod::to_lower_root, result = T.string;
            else if (m == "to_upper_root") b = BMethod::to_upper_root, result = T.string;
            else if (m == "find") b = BMethod::find, params = {nullptr}, result = T.optional_of(T.usize);
            else if (m == "find_last") b = BMethod::find_last, params = {nullptr}, result = T.optional_of(T.usize);
            else if (m == "to_bytes") b = BMethod::to_bytes, result = T.list_of(T.u8);
            else if (m == "interned") b = BMethod::interned, result = T.string;
            // A part of the text, like a slice: a `str`'s is a `str` and a `String`'s a `String`.
            else if (m == "trim") b = BMethod::text_trim, result = recv;
            else if (m == "trim_start") b = BMethod::text_trim_start, result = recv;
            else if (m == "trim_end") b = BMethod::text_trim_end, result = recv;
            else if (m == "trim_prefix") b = BMethod::trim_prefix, params = {nullptr}, result = recv;
            else if (m == "trim_suffix") b = BMethod::trim_suffix, params = {nullptr}, result = recv;
            else if (m == "split") b = BMethod::split, params = {nullptr}, result = T.list_of(T.string);
            else if (m == "split_once") {
                b = BMethod::split_once, params = {nullptr}, result = T.optional_of(T.tuple_of({T.string, T.string}));
            }
            else if (m == "split_whitespace") b = BMethod::split_whitespace, result = T.list_of(T.string);
            else if (m == "lines") b = BMethod::lines, result = T.list_of(T.string);
            else if (m == "replace") b = BMethod::text_replace, params = {nullptr, nullptr}, result = T.string;
            else if (m == "repeat") b = BMethod::repeat, params = {T.usize}, result = T.string;
            else if (m == "pad_start") b = BMethod::pad_start, params = {T.usize, T.rune}, result = T.string;
            else if (m == "pad_end") b = BMethod::pad_end, params = {T.usize, T.rune}, result = T.string;
            else if (m == "runes" || m == "chars") {
                // Nothing holds the runes or the UTF-16 units, so they're only gone over in place.
                if (e != for_iter_) {
                    error(e->callee->span, q(m) + " goes over the text in a `for` loop: " + q("for x in s." + std::string(m) + "()"));
                    check_args(e);
                    return T.error;
                }
                b = m == "runes" ? BMethod::runes : BMethod::chars, result = recv;
            } else if (!owned) {
                if (m == "push" || m == "push_str" || m == "clear" || m == "reserve" || m == "truncate") {
                    error(e->callee->span, "a `str` can't change; make a `String` with " + q("String(...)"));
                    check_args(e);
                    return T.error;
                }
            } else if (m == "push") b = BMethod::push, changes = true, params = {T.rune};
            // These only look at the text they're given, so it can be a `str` or a `String`;
            // `nullptr` stands for either.
            else if (m == "push_str") b = BMethod::push_str, changes = true, params = {nullptr};
            else if (m == "clear") b = BMethod::clear, changes = true;
            else if (m == "reserve") b = BMethod::reserve, changes = true, params = {T.usize};
            else if (m == "truncate") b = BMethod::truncate, changes = true, params = {T.usize};
        } else if (recv->kind == TypeKind::map || recv->kind == TypeKind::set) {
            bool map = recv->kind == TypeKind::map;
            Type* look = lookup_key(recv);
            if (m == "len") b = BMethod::len, result = T.usize;
            else if (m == "is_empty") b = BMethod::is_empty, result = T.bool_;
            // Java's and fastutil's tables don't say how many keys fit.
            else if (m == "capacity" && (recv->table == TableKind::native || recv->table == TableKind::linked)) {
                b = BMethod::capacity, result = T.usize;
            }
            else if (m == "keep_order" && recv->table == TableKind::java) b = BMethod::keep_order, changes = true;
            else if (m == "forget_order" && recv->table == TableKind::java) b = BMethod::forget_order, changes = true;
            else if (m == "keeps_order" && recv->table == TableKind::java) b = BMethod::keeps_order, result = T.bool_;
            else if (m == "compute_if_absent" && map && recv->table == TableKind::java) {
                b = BMethod::compute_if_absent, changes = true, params = {recv->key, recv->elem}, result = T.bool_;
            }
            else if (m == "insert") b = BMethod::insert, changes = true, params = map ? std::vector<Type*>{recv->key, recv->elem}
                                                                                         : std::vector<Type*>{recv->elem};
            else if (m == "remove") b = BMethod::remove, changes = true, params = {look}, result = map ? T.optional_of(recv->elem) : T.unit;
            else if (m == "contains") b = BMethod::contains, params = {look}, result = T.bool_;
            else if (m == "get" && map) b = BMethod::get, params = {look}, result = T.optional_of(recv->elem);
            else if (m == "find" && map) return find_method(e, recv, look);
            else if (m == "values" && map) return values_method(e, recv);
            else if (m == "clear") b = BMethod::clear, changes = true;
            // A tree grows a node at a time, so there's no room to make.
            else if (m == "reserve" && recv->table != TableKind::sorted) b = BMethod::reserve, changes = true, params = {T.usize};
            // fastutil's `trim()`, which shrinks the table to the smallest that holds its keys.
            else if (m == "trim" && recv->table == TableKind::fastutil) b = BMethod::trim, changes = true;
            // Taking out the keys a loop over the table marked, as a loop that calls the iterator's
            // `remove` on them does in fastutil, which goes over some keys later than a loop that
            // takes none out; it gives that order, as each key's place in the marking loop (D173).
            else if (m == "remove_marked" && recv->table == TableKind::fastutil) {
                b = BMethod::remove_marked, changes = true, params = {T.list_of(T.bool_)}, result = T.list_of(T.usize);
            }
            // A linked table's two ends, as fastutil's linked tables and Java's `SequencedMap` and
            // `SequencedSet` have them: a key at an end, taking one out, moving a key to one, and
            // putting a key at one, where it moves if it's there already (D109).
            // A sorted table's ends are its least and greatest keys, and it finds the nearest key
            // on either side of one, as Java's `NavigableMap` does (D112).
            else if (recv->table == TableKind::linked || recv->table == TableKind::sorted) {
                Type* key = map ? recv->key : recv->elem;
                bool sorted = recv->table == TableKind::sorted;
                if (m == "first" || m == "last") b = m == "first" ? BMethod::first : BMethod::last, result = T.optional_of(key);
                else if (m == "pop_first" || m == "pop_last") {
                    b = m == "pop_first" ? BMethod::pop_first : BMethod::pop_last, changes = true;
                    result = T.optional_of(map ? recv->entry : recv->elem);
                } else if (sorted && (m == "floor" || m == "ceiling" || m == "lower" || m == "higher")) {
                    b = m == "floor" ? BMethod::floor : m == "ceiling" ? BMethod::ceiling : m == "lower" ? BMethod::lower : BMethod::higher;
                    params = {look}, result = T.optional_of(key);
                    if (!is_copy(key) && !is_bad(key)) {
                        error(e->callee->span, q(m) + " copies the key out, so it needs keys that are `Copy`, and " + name_of(key) +
                                                   " owns memory; go over the keys from it with " + q("for k in s.range(x..)"));
                        check_args(e);
                        return T.error;
                    }
                } else if (sorted && m == "range") {
                    return range_method(e, recv, look);
                } else if (sorted) {
                } else if (m == "move_to_first" || m == "move_to_last") {
                    b = m == "move_to_first" ? BMethod::move_to_first : BMethod::move_to_last, changes = true, params = {look};
                    result = T.bool_;
                } else if (m == "insert_first" || m == "insert_last") {
                    b = m == "insert_first" ? BMethod::insert_first : BMethod::insert_last, changes = true;
                    params = map ? std::vector<Type*>{recv->key, recv->elem} : std::vector<Type*>{recv->elem};
                }
                if ((b == BMethod::first || b == BMethod::last) && !is_copy(key) && !is_bad(key)) {
                    error(e->callee->span, q(m) + " copies the key out, so it needs keys that are `Copy`, and " + name_of(key) +
                                               " owns memory; take it out with " + q(b == BMethod::first ? "pop_first" : "pop_last") +
                                               ", or read it in a loop, which starts at the " + (sorted ? "least" : "first"));
                    check_args(e);
                    return T.error;
                }
            }
            if (b == BMethod::get && !is_copy(recv->elem) && !is_bad(recv->elem)) {
                error(e->callee->span, "`get` copies the value out, so it needs values that are `Copy`, and " + name_of(recv->elem) +
                                           " owns memory; look at it where it is with " + q("if let v = m.find(key)") +
                                           ", or with `m[key]` when the key is there");
                check_args(e);
                return T.error;
            }
        } else if (recv->boxed && !recv->shared && m == "into_ptr") {
            // CLX-333: the box's value, kept where it is, as a pointer C can hold, such as the
            // user data it hands back to a callback, until `p.to_box()` takes it back. Rust's
            // `Box::into_raw`.
            if (!e->args.empty()) {
                error(e->span, "`into_ptr` takes no arguments");
                check_args(e);
                return T.error;
            }
            e->bmethod = BMethod::box_into_ptr;
            return T.pointer_of(recv->elem, false);
        } else if (recv->boxed) {
            // A box has no methods of its own: what's called is its value's.
            error(e->callee->span, name_of(recv) + " has no method " + q(m) + "; its value is " +
                                       q(place_text(e->callee->lhs) + ".value") + ", as in " +
                                       q(place_text(e->callee->lhs) + ".value." + std::string(m) + "()"));
            check_args(e);
            return T.error;
        } else if (recv->heap) {
            // Java's `PriorityQueue`: the least element comes out first, and a loop goes in the
            // order of the heap's array (D113).
            Type* el = recv->elem;
            if (m == "len") b = BMethod::len, result = T.usize;
            else if (m == "is_empty") b = BMethod::is_empty, result = T.bool_;
            else if (m == "capacity") b = BMethod::capacity, result = T.usize;
            else if (m == "push") b = BMethod::push, changes = true, params = {el};
            else if (m == "pop") b = BMethod::pop, changes = true, result = T.optional_of(el);
            else if (m == "peek") b = BMethod::peek, result = T.optional_of(el);
            else if (m == "clear") b = BMethod::clear, changes = true;
            else if (m == "reserve") b = BMethod::reserve, changes = true, params = {T.usize};
            else if (m == "contains") b = BMethod::contains, params = {el}, result = T.bool_;
            else if (m == "remove") b = BMethod::remove, changes = true, params = {el}, result = T.bool_;
            else if (m == "remove_marked") b = BMethod::remove_marked, changes = true, params = {T.list_of(T.bool_)};
            if (b == BMethod::peek && !is_copy(el) && !is_bad(el)) {
                error(e->callee->span, "`peek` copies the element out, so it needs elements that are `Copy`, and " + name_of(el) +
                                           " owns memory; take it out with `pop`, or read it in a loop, which starts with it");
                check_args(e);
                return T.error;
            }
        } else if (recv->kind == TypeKind::deque) {
            // Java's `ArrayDeque`: added to and taken from at both ends, with the names a
            // `LinkedMap` has for its ends.
            Type* el = recv->elem;
            if (m == "len") b = BMethod::len, result = T.usize;
            else if (m == "is_empty") b = BMethod::is_empty, result = T.bool_;
            else if (m == "capacity") b = BMethod::capacity, result = T.usize;
            else if (m == "push_first") b = BMethod::push_first, changes = true, params = {el};
            else if (m == "push_last") b = BMethod::push_last, changes = true, params = {el};
            else if (m == "pop_first") b = BMethod::pop_first, changes = true, result = T.optional_of(el);
            else if (m == "pop_last") b = BMethod::pop_last, changes = true, result = T.optional_of(el);
            else if (m == "first") b = BMethod::first, result = T.optional_of(el);
            else if (m == "last") b = BMethod::last, result = T.optional_of(el);
            else if (m == "clear") b = BMethod::clear, changes = true;
            else if (m == "reserve") b = BMethod::reserve, changes = true, params = {T.usize};
            else if (m == "contains") b = BMethod::contains, params = {el}, result = T.bool_;
            if ((b == BMethod::first || b == BMethod::last) && !is_copy(el) && !is_bad(el)) {
                error(e->callee->span, q(m) + " copies the element out, so it needs elements that are `Copy`, and " + name_of(el) +
                                           " owns memory; read it in place with " + q(b == BMethod::first ? "d[0]" : "d[d.len() - 1]"));
                check_args(e);
                return T.error;
            }
        } else if (recv->kind == TypeKind::slot_map) {
            // Values reached by the handles their inserts gave back (CLX-69). A handle is a key, as
            // a map's is, so the names are a map's.
            Type* el = recv->elem;
            Type* h = T.handle_of(el);
            if (m == "len") b = BMethod::len, result = T.usize;
            else if (m == "is_empty") b = BMethod::is_empty, result = T.bool_;
            else if (m == "capacity") b = BMethod::capacity, result = T.usize;
            else if (m == "insert") b = BMethod::insert, changes = true, params = {el}, result = h;
            else if (m == "remove") b = BMethod::remove, changes = true, params = {h}, result = T.optional_of(el);
            else if (m == "contains") b = BMethod::contains, params = {h}, result = T.bool_;
            else if (m == "get") b = BMethod::get, params = {h}, result = T.optional_of(el);
            else if (m == "find") return find_method(e, recv, h);
            else if (m == "clear") b = BMethod::clear, changes = true;
            else if (m == "reserve") b = BMethod::reserve, changes = true, params = {T.usize};
            else if (m == "handles") b = BMethod::handles, result = T.list_of(h);
            if (b == BMethod::get && !is_copy(el) && !is_bad(el)) {
                error(e->callee->span, "`get` copies the value out, so it needs values that are `Copy`, and " + name_of(el) +
                                           " owns memory; look at it where it is with " + q("if let v = m.find(h)") +
                                           ", or with `m[h]` when the handle's value is there");
                check_args(e);
                return T.error;
            }
        } else if (recv->kind == TypeKind::handle) {
            if (m == "index") b = BMethod::handle_index, result = T.u32;
            else if (m == "generation") b = BMethod::handle_generation, result = T.u32;
        } else if (recv->kind == TypeKind::array) {
            // An array's length is fixed, so it has the methods of a list that keep the length (CLX-142).
            Type* el = recv->elem;
            BMethod cm = closure_method(m);
            if (cm != BMethod::none && cm != BMethod::list_retain) return list_closure_call(e, recv, cm);
            if (m == "len") b = BMethod::len, result = T.usize;
            else if (m == "is_empty") b = BMethod::is_empty, result = T.bool_;
            else if (m == "contains") b = BMethod::contains, params = {el}, result = T.bool_;
            else if (m == "sort") b = BMethod::sort, changes = true;
            else if (m == "reverse") b = BMethod::reverse, changes = true;
            else if (m == "sum") b = BMethod::list_sum, result = el;
            else if (m == "min") b = BMethod::list_min, result = T.optional_of(el);
            else if (m == "max") b = BMethod::list_max, result = T.optional_of(el);
            else if (m == "swap") b = BMethod::swap, changes = true, params = {T.usize, T.usize};
            else if (m == "as_ptr") b = BMethod::as_ptr, result = T.pointer_of(el, true);
            else if (m == "as_mut_ptr") b = BMethod::as_mut_ptr, changes = true, result = T.pointer_of(el, false);
            else if (m == "to_list") b = BMethod::to_list, result = T.list_of(el);
            else if (m == "join" && (el->kind == TypeKind::string || el->kind == TypeKind::str)) {
                b = BMethod::join, params = {nullptr}, result = T.string;
            } else if (m == "push" || m == "pop" || m == "insert" || m == "remove" || m == "swap_remove" || m == "truncate" ||
                       m == "clear" || m == "extend" || m == "retain" || m == "reserve" || m == "capacity") {
                error(e->callee->span, name_of(recv) + " has no method " + q(m) + "; an array's length is fixed, so make a list of it with " +
                                           q(place_text(e->callee->lhs) + ".to_list()") + ", or declare it as a " +
                                           q("List<" + std::string(el->name) + ">"));
                check_args(e);
                return T.error;
            }
            if (b == BMethod::to_list) {
                if (const Type* h = handle_inside(el)) {
                    error(e->callee->span, "`to_list` copies the elements, and " + name_of(el) + " can't be copied" +
                                               (h == el ? "" : ", since it holds " + name_of(h)));
                    check_args(e);
                    return T.error;
                }
            }
        } else {
            Type* el = recv->elem;
            if (recv->kind == TypeKind::list && closure_method(m) != BMethod::none) return list_closure_call(e, recv, closure_method(m));
            if (m == "len") b = BMethod::len, result = T.usize;
            else if (m == "is_empty") b = BMethod::is_empty, result = T.bool_;
            else if (m == "capacity") b = BMethod::capacity, result = T.usize;
            else if (m == "push") b = BMethod::push, changes = true, params = {el};
            else if (m == "pop") b = BMethod::pop, changes = true, result = T.optional_of(el);
            else if (m == "clear") b = BMethod::clear, changes = true;
            else if (m == "insert") b = BMethod::insert, changes = true, params = {T.usize, el};
            else if (m == "remove") b = BMethod::remove, changes = true, params = {T.usize}, result = el;
            else if (m == "swap_remove") b = BMethod::swap_remove, changes = true, params = {T.usize}, result = el;
            else if (m == "swap") b = BMethod::swap, changes = true, params = {T.usize, T.usize};
            else if (m == "truncate") b = BMethod::truncate, changes = true, params = {T.usize};
            else if (m == "reserve") b = BMethod::reserve, changes = true, params = {T.usize};
            else if (m == "contains") b = BMethod::contains, params = {el}, result = T.bool_;
            else if (m == "sort") b = BMethod::sort, changes = true;
            else if (m == "reverse" && recv->kind == TypeKind::list && !recv->arena_list) b = BMethod::reverse, changes = true;
            else if (m == "sum" && recv->kind == TypeKind::list && !recv->arena_list) b = BMethod::list_sum, result = el;
            else if (m == "min" && recv->kind == TypeKind::list && !recv->arena_list) b = BMethod::list_min, result = T.optional_of(el);
            else if (m == "max" && recv->kind == TypeKind::list && !recv->arena_list) b = BMethod::list_max, result = T.optional_of(el);
            else if (m == "extend" && recv->kind == TypeKind::list) return extend_call(e, recv);
            else if (m == "as_ptr") b = BMethod::as_ptr, result = T.pointer_of(el, true);
            else if (m == "as_mut_ptr") b = BMethod::as_mut_ptr, changes = true, result = T.pointer_of(el, false);
            else if (m == "set_len") b = BMethod::set_len, changes = true, needs_unsafe = true, params = {T.usize};
            else if (m == "to_list" && recv->arena_list) b = BMethod::to_list, result = T.list_of(el);
            else if (m == "join" && (el->kind == TypeKind::string || el->kind == TypeKind::str) && !recv->arena_list) {
                b = BMethod::join, params = {nullptr}, result = T.string;
            }
        }
        if (b == BMethod::none) {
            if (recv->kind == TypeKind::optional && optional_slip(e, recv, "")) return T.error;
            bool is_text = recv->kind == TypeKind::string || recv->kind == TypeKind::str;
            error(e->callee->span, name_of(recv) + " has no method " + q(m) +
                                       (recv->kind == TypeKind::deque       ? deque_hint(m)
                                        : recv->kind == TypeKind::slot_map  ? slot_hint(m)
                                        : recv->heap                        ? heap_hint(m)
                                        : is_text && !text_hint(m, recv->kind == TypeKind::str).empty()
                                            ? text_hint(m, recv->kind == TypeKind::str)
                                                                            : loop_hint(m)));
            check_args(e);
            return T.error;
        }
        e->bmethod = b;
        if (e->args.size() != params.size()) {
            if (recv->kind == TypeKind::optional && optional_slip(e, recv, params.empty() ? "no arguments" : "one argument")) {
                return T.error;
            }
            error(e->span, q(m) + " takes " +
                               (params.empty() ? std::string("no arguments")
                                               : params.size() == 1 ? std::string("one argument")
                                                                    : std::to_string(params.size()) + " arguments"));
            check_args(e);
            return T.error;
        }
        for (std::size_t i = 0; i < params.size(); i++) {
            Arg& a = e->args[i];
            if (a.name || a.is_mut) error(a.span, "this argument can't be named or `mut`");
            // `names.contains(word)` only looks at `word`, so it can be a `str` (CLX-141).
            Expr* saved_view = str_view_ok_;
            if (b == BMethod::contains && params[i] == T.string) str_view_ok_ = a.value;
            Type* at = check(a.value, params[i]);
            str_view_ok_ = saved_view;
            if (!params[i] && !is_bad(at) && at->kind != TypeKind::str && at->kind != TypeKind::string) {
                error(a.value->span, q(m) + " takes a `str` or a `String`, not " + a_type(at));
                return T.error;
            }
        }
        if (needs_unsafe) {
            if (unsafe_depth_ == 0) {
                error(e->callee->span, q(m) + " can expose memory that was never written, so it needs `unsafe`");
            }
            unsafe_used_ = true;
        }
        // Reported without returning, so the receiver still counts as changed.
        if (b == BMethod::set_len && !is_copy(recv->elem) && !is_bad(recv->elem)) {
            error(e->callee->span, "`set_len` needs elements that are `Copy`, since it neither drops nor makes them, and " +
                                       name_of(recv->elem) + " owns memory");
            result = T.error;
        }
        if (b == BMethod::sort && !orderable(recv->elem) && !is_bad(recv->elem)) {
            error(e->callee->span, "`sort` compares with `<`, which " + name_of(recv->elem) + " doesn't have" +
                                       lacking(recv->elem, p_order));
            result = T.error;
        }
        if (b == BMethod::list_sum && recv->elem->kind != TypeKind::int_ && recv->elem->kind != TypeKind::float_ &&
            !is_bad(recv->elem)) {
            error(e->callee->span, "`sum` adds numbers, and " + name_of(recv) + " holds " + name_of(recv->elem));
            return T.error;
        }
        // Floats have no `Order`, but `min` and `max` are Java's `Math.min` and `Math.max` on them.
        if ((b == BMethod::list_min || b == BMethod::list_max) && recv->elem->kind != TypeKind::float_ &&
            !orderable(recv->elem) && !is_bad(recv->elem)) {
            error(e->callee->span, q(m) + " compares with `<`, which " + name_of(recv->elem) + " doesn't have" +
                                       lacking(recv->elem, p_order));
            return T.error;
        }
        if (b == BMethod::list_min || b == BMethod::list_max) {
            if (const Type* h = handle_inside(recv->elem)) {
                error(e->callee->span, q(m) + " gives a copy of the element, and " + name_of(h) + " can't be copied; find its index with " +
                                           q("position"));
                return T.error;
            }
        }
        if (b == BMethod::contains && (recv->kind == TypeKind::list || recv->kind == TypeKind::deque) && !equatable(recv->elem) &&
            !is_bad(recv->elem)) {
            error(e->callee->span, "`contains` compares with `==`, which " + name_of(recv->elem) + " doesn't have");
            return T.error;
        }
        if (changes) {
            Expr* lhs = e->callee->lhs;
            if (Local* root = place_root(lhs)) {
                require_writable(lhs, root, false);
                // D48: the string being added can't be the one it's added to.
                if (b == BMethod::push_str && mentions(e->args[0].value, root)) {
                    error(e->args[0].value->span, q(text(root->name)) + " is changed by `push_str`, so it can't be "
                                                  "what's pushed; push a copy");
                } else if (b == BMethod::push_str && e->args[0].value->kind == ExprKind::string_lit &&
                           !e->args[0].value->parts->interpolations.empty()) {
                    // Nothing pushed mentions the string, so the parts print straight into it.
                    e->print_into = true;
                }
            } else {
                error(lhs->span, q(m) + " changes " + name_of(recv) + ", so call it on a variable");
            }
        }
        return result;
    }

    // `xs.extend(ys)`: a copy of each element of the list or array `ys`, added to the end of `xs`
    // in one go, as one copy of the bytes when the elements are `Copy` (CLX-111).
    Type* extend_call(Expr* e, Type* recv) {
        e->bmethod = BMethod::extend;
        Type* el = recv->elem;
        if (e->args.size() != 1) {
            error(e->span, "`extend` takes one argument, the list or array whose elements it adds");
            check_args(e);
            return T.error;
        }
        Arg& a = e->args[0];
        if (a.name || a.is_mut) error(a.span, "this argument can't be named or `mut`");
        // A literal is an array of the list's elements, so nothing is allocated for it.
        Expr* v = a.value;
        Type* want = nullptr;
        if (v->kind == ExprKind::array_lit) {
            want = v->parts->repeat || v->parts->elems.empty() ? T.list_of(el) : T.array_of(el, v->parts->elems.size());
        }
        Type* at = check(v, want);
        if (is_bad(at) || is_bad(el)) return T.error;
        if ((at->kind != TypeKind::list && at->kind != TypeKind::array) || at->elem != el) {
            error(v->span, "`extend` adds the elements of a list or an array of " + name_of(el) + ", not " + a_type(at));
            return T.error;
        }
        if (const Type* h = handle_inside(el)) {
            error(e->callee->span, "`extend` copies the elements, and " + name_of(el) + " can't be copied" +
                                       (h == el ? "" : ", since it holds " + name_of(h)));
            return T.error;
        }
        Expr* lhs = e->callee->lhs;
        if (Local* root = place_root(lhs)) {
            require_writable(lhs, root, false);
            // D48: the list can't grow under the elements being copied from it.
            if (mentions(v, root)) {
                error(v->span, q(text(root->name)) + " is changed by `extend`, so it can't be what's added; add a copy");
            }
        } else {
            error(lhs->span, "`extend` changes " + name_of(recv) + ", so call it on a variable");
        }
        return T.unit;
    }

    // What `n` is, if it's one of the names a list or a primitive has of its own, as
    // `static_call`, `prim_method`, `builtin_method` and the constants read them: "a method", "a
    // function" or "a constant", for an error; or null.
    static const char* own_name(const Type* t, std::string_view n) {
        auto in = [&](std::initializer_list<const char*> names) {
            for (const char* x : names) {
                if (n == x) return true;
            }
            return false;
        };
        // An array has a list's methods, or those of them that keep its length (CLX-324).
        if (t->kind == TypeKind::list || t->kind == TypeKind::array) return list_method(n) ? "a method" : nullptr;
        if (t->kind == TypeKind::string) {
            if (in({"from_utf8"})) return "a function";
            if (in({"push", "push_str", "clear", "truncate", "reserve"})) return "a method";
        }
        if (t->kind == TypeKind::str || t->kind == TypeKind::string) {
            if (in({"as_ptr", "byte_at", "chars", "contains", "ends_with", "find", "find_last", "interned", "is_empty", "len",
                    "lines", "pad_end", "pad_start", "repeat", "replace", "runes", "split", "split_once", "split_whitespace",
                    "starts_with", "to_bytes", "to_lower_root", "to_upper_root", "trim", "trim_end", "trim_prefix",
                    "trim_start", "trim_suffix", "utf16_len", "copy", "java_hash"})) {
                return "a method";
            }
            return nullptr;
        }
        bool num = t->kind == TypeKind::int_ || t->kind == TypeKind::float_;
        if (num || t->kind == TypeKind::char_ || t->kind == TypeKind::rune) {
            if (in({"wrap", "saturate", "nearest", "round", "try_from"})) return "a function";
        }
        if (num) {
            if (in({"parse", "parse_radix", "div_wide", "from_bits"})) return "a function";
            if (in({"MIN", "MAX", "INFINITY", "NEG_INFINITY", "NAN", "MIN_POSITIVE"})) return "a constant";
            if (in({"abs", "ceil", "checked_add", "checked_div", "checked_mul", "checked_rem", "checked_sub", "count_ones",
                    "floor", "floor_div", "floor_mod", "is_finite", "is_infinite", "is_nan", "leading_zeros", "max", "min", "mul_add", "rint",
                    "rotate_left", "rotate_right", "saturating_add", "saturating_mul", "saturating_sub", "sqrt", "to_bits",
                    "total_cmp", "trailing_zeros", "widening_mul", "wrapping_add", "wrapping_mul", "wrapping_sub"})) {
                return "a method";
            }
        }
        return nullptr;
    }

    // Whether a list has a method named `m` of its own, as `builtin_method` reads them.
    static bool list_method(std::string_view m) {
        static const char* const names[] = {
            "len",     "is_empty", "capacity", "push",    "pop",       "clear",      "insert", "remove",  "swap_remove",
            "swap",    "truncate", "reserve",  "contains", "sort",     "reverse",    "sum",    "min",     "max",
            "extend",  "as_ptr",   "as_mut_ptr", "set_len", "to_list", "join",       "copy",   "enumerate", "iter"};
        for (const char* n : names) {
            if (m == n) return true;
        }
        return closure_method(m) != BMethod::none;
    }

    // The methods of a list that call a closure, or a function, on its elements (CLX-98).
    static BMethod closure_method(std::string_view m) {
        if (m == "map") return BMethod::list_map;
        if (m == "filter") return BMethod::list_filter;
        if (m == "retain") return BMethod::list_retain;
        if (m == "any") return BMethod::list_any;
        if (m == "all") return BMethod::list_all;
        if (m == "count") return BMethod::list_count;
        if (m == "find") return BMethod::list_find;
        if (m == "position") return BMethod::list_position;
        if (m == "sort_by") return BMethod::sort_by;
        if (m == "sort_by_key") return BMethod::sort_by_key;
        return BMethod::none;
    }

    // How a call of the method `b` is written, for its errors.
    static std::string closure_example(BMethod b) {
        switch (b) {
            case BMethod::list_map: case BMethod::opt_map: return "|x| x * 2";
            case BMethod::sort_by: return "|a, b| a.cmp(b)";
            case BMethod::sort_by_key: return "|x| x.len()";
            default: return "|x| x > 0";
        }
    }

    // What a method that calls its argument was given: a closure, whose parameters are `params`
    // and which gives back `result`, or anything for null; or a function value, or a parameter
    // holding a closure or a function, that takes `params` and gives back `result`. What it's
    // called as, or null after an error.
    Type* method_callable(Expr* e, BMethod b, Expr* arg, const std::vector<Type*>& params, Type* result) {
        std::string m(text(e->callee->member));
        std::vector<std::uint8_t> modes(params.size(), static_cast<std::uint8_t>(ParamMode::read));
        if (arg->kind == ExprKind::closure) {
            if (!fn_) {
                error(arg->span, "a closure can only be written in a function");
                return nullptr;
            }
            Item* it = closure_fn(arg, params, result, false);
            if (arg->parts->params.size() != params.size() || is_bad(it->result_type)) return nullptr;
            arg->type = closure_type(it);
            return arg->type->call;
        }
        Type* t = check(arg, nullptr);
        if (is_bad(t)) return nullptr;
        if ((t->kind == TypeKind::param || t->kind == TypeKind::closure) && t->call_mut) {
            error(arg->span, q(m) + " takes an `Fn`, whose closures only read what they capture, so it can't be given one "
                                 "that's `FnMut`, which can change what it captures");
            return nullptr;
        }
        Type* sig = t->kind == TypeKind::fn_ ? t : callable(t);
        if (!sig) {
            error(arg->span, q(m) + " calls what it's given on " + (b == BMethod::opt_map ? "the value" : "each element") +
                                 ", so it takes a closure, as in " + q(closure_example(b)) + ", or a function, not " + a_type(t));
            return nullptr;
        }
        bool fits = sig->elems.size() == params.size() && !sig->unsafe_fn && !is_bad(sig->elem);
        for (std::size_t i = 0; fits && i < params.size(); i++) {
            fits = sig->elems[i] == params[i] && sig->modes[i] == static_cast<std::uint8_t>(ParamMode::read);
        }
        if (fits && result) fits = sig->elem == result;
        if (!fits) {
            Type* want = T.fn_of(params, modes, result ? result : sig->elem, false);
            error(arg->span, q(m) + " calls it as " + q(callable_text(want)) + ", so it can't be " + a_type(t));
            return nullptr;
        }
        return sig;
    }

    // `xs.map(|x| ...)` and the other methods of a list that call a closure on its elements.
    Type* list_closure_call(Expr* e, Type* recv, BMethod b) {
        std::string m(text(e->callee->member));
        e->bmethod = b;
        Type* el = recv->elem;
        if (e->args.size() != 1) {
            error(e->span, q(m) + " takes one argument, a closure, as in " + q("xs." + m + "(" + closure_example(b) + ")"));
            check_args(e);
            return T.error;
        }
        Arg& a = e->args[0];
        if (a.name || a.is_mut) error(a.span, "this argument can't be named or `mut`");
        std::vector<Type*> params{el};
        if (b == BMethod::sort_by) params.push_back(el);
        Type* want = b == BMethod::list_map || b == BMethod::sort_by_key ? nullptr
                     : b == BMethod::sort_by                            ? ordering_type()
                                                                        : T.bool_;
        Type* sig = method_callable(e, b, a.value, params, want);
        bool changes = b == BMethod::list_retain || b == BMethod::sort_by || b == BMethod::sort_by_key;
        Type* result = T.unit;
        if (sig && !is_bad(el)) {
            Type* r = sig->elem;
            switch (b) {
                case BMethod::list_map:
                    if (r->kind == TypeKind::unit) {
                        bool array = recv->kind == TypeKind::array;
                        error(a.value->span, std::string("`map` makes ") + (array ? "an array" : "a list") +
                                                 " of what the closure gives back, and it gives back nothing; go over the " +
                                                 (array ? "array" : "list") + " with a `for` loop");
                        result = T.error;
                    } else {
                        // An array's is an array of the same length (CLX-142).
                        result = recv->kind != TypeKind::array ? T.list_of(r)
                                 : recv->size                  ? T.array_sized(r, recv->size)
                                                               : T.array_of(r, recv->length);
                    }
                    break;
                case BMethod::list_filter: case BMethod::list_find:
                    if (const Type* h = handle_inside(el)) {
                        error(e->callee->span, q(m) + " copies the elements it keeps, and " + name_of(el) + " can't be copied" +
                                                   (h == el ? "" : ", since it holds " + name_of(h)) +
                                                   (b == BMethod::list_filter ? "; keep them in place with `retain`" : ""));
                        result = T.error;
                    } else {
                        result = b == BMethod::list_filter ? T.list_of(el) : T.optional_of(el);
                    }
                    break;
                case BMethod::list_any: case BMethod::list_all: result = T.bool_; break;
                case BMethod::list_count: result = T.usize; break;
                case BMethod::list_position: result = T.optional_of(T.usize); break;
                case BMethod::sort_by_key:
                    if (!is_bad(r) && (!orderable(r) || !is_copy(r))) {
                        error(a.value->span, "`sort_by_key` compares the keys the closure gives back with `<`, so they must be "
                                             "`Copy` and have `Order`, and " + name_of(r) +
                                             (orderable(r) ? " owns memory" : " has no `Order`" + lacking(r, p_order)) +
                                             "; compare the elements with " + q("sort_by(|a, b| ...)"));
                        result = T.error;
                    }
                    break;
                default: break;
            }
        } else {
            result = T.error;
        }
        if (changes) {
            Expr* lhs = e->callee->lhs;
            if (Local* root = place_root(lhs)) {
                require_writable(lhs, root, false);
                // The list changes while the closure runs, so the closure can't read it.
                bool reads = a.value->kind == ExprKind::closure && a.value->item &&
                             std::find(a.value->item->captures.begin(), a.value->item->captures.end(), root) !=
                                 a.value->item->captures.end();
                if (reads || (a.value->kind != ExprKind::closure && mentions(a.value, root))) {
                    error(a.value->span, q(text(root->name)) + " is changed by " + q(m) +
                                             ", so the closure can't read it; copy what it needs into a variable first");
                }
            } else {
                error(lhs->span, q(m) + " changes " + name_of(recv) + ", so call it on a variable");
            }
        }
        return result;
    }

    // `opt.map(|x| ...)`: what the closure gives back for the optional's value, or `none`.
    Type* optional_map(Expr* e, Type* recv) {
        e->bmethod = BMethod::opt_map;
        if (e->args.size() != 1) {
            if (optional_slip(e, recv, "one argument, a closure")) return T.error;
            error(e->span, "`map` takes one argument, a closure, as in " + q("opt.map(|x| x * 2)"));
            check_args(e);
            return T.error;
        }
        Arg& a = e->args[0];
        if (a.name || a.is_mut) error(a.span, "this argument can't be named or `mut`");
        Type* sig = method_callable(e, BMethod::opt_map, a.value, {recv->elem}, nullptr);
        if (!sig || is_bad(recv->elem)) return T.error;
        Type* r = sig->elem;
        if (r->kind == TypeKind::unit) {
            error(a.value->span, "`map` makes an optional of what the closure gives back, and it gives back nothing; "
                                 "use `if let x = opt { ... }`");
            return T.error;
        }
        if (r->kind == TypeKind::optional) {
            error(a.value->span, "this closure gives back " + a_type(r) + ", and an optional can't hold another optional; "
                                 "use `if let x = opt { ... }`");
            return T.error;
        }
        return T.optional_of(r);
    }

    // Pointer methods, including `addr` on an `extern "C" fn`. The caller checks `unsafe`.
    Type* pointer_method(Expr* e, Type* recv) {
        std::string_view m = text(e->callee->member);
        e->call = CallKind::builtin_method;
        BMethod b = BMethod::none;
        Type* param = nullptr;
        Type* param2 = nullptr;
        Type* result = T.unit;
        bool need_copy = false;
        bool need_mut = false;
        bool need_atomic_int = false;
        if (m == "read") b = BMethod::ptr_read, result = recv->elem, need_copy = true;
        else if (m == "write") b = BMethod::ptr_write, param = recv->elem, need_copy = true, need_mut = true;
        else if (m == "read_at") b = BMethod::ptr_read_at, param = T.usize, result = recv->elem, need_copy = true;
        else if (m == "write_at") b = BMethod::ptr_write_at, param = T.usize, param2 = recv->elem, need_copy = true, need_mut = true;
        else if (m == "add") b = BMethod::ptr_add, param = T.usize, result = recv;
        else if (m == "copy_from") b = BMethod::ptr_copy_from, param = T.pointer_of(recv->elem, true), param2 = T.usize, need_copy = true, need_mut = true;
        else if (m == "copy_overlapping") b = BMethod::ptr_copy_overlapping, param = T.pointer_of(recv->elem, true), param2 = T.usize, need_copy = true, need_mut = true;
        else if (m == "zero") b = BMethod::ptr_zero, param = T.usize, need_copy = true, need_mut = true;
        else if (m == "atomic_load_relaxed") b = BMethod::ptr_atomic_load_relaxed, result = recv->elem, need_atomic_int = true;
        else if (m == "atomic_load_acquire") b = BMethod::ptr_atomic_load_acquire, result = recv->elem, need_atomic_int = true;
        else if (m == "atomic_store_relaxed") b = BMethod::ptr_atomic_store_relaxed, param = recv->elem, need_mut = true, need_atomic_int = true;
        else if (m == "atomic_store_release") b = BMethod::ptr_atomic_store_release, param = recv->elem, need_mut = true, need_atomic_int = true;
        else if (m == "atomic_cas_acq_rel") b = BMethod::ptr_atomic_cas_acq_rel, param = recv->elem, param2 = recv->elem, result = T.bool_, need_mut = true, need_atomic_int = true;
        else if (m == "atomic_fetch_add_relaxed") b = BMethod::ptr_atomic_fetch_add_relaxed, param = recv->elem, result = recv->elem, need_mut = true, need_atomic_int = true;
        else if (m == "atomic_fetch_add_acq_rel") b = BMethod::ptr_atomic_fetch_add_acq_rel, param = recv->elem, result = recv->elem, need_mut = true, need_atomic_int = true;
        else if (m == "atomic_load_seq_cst") b = BMethod::ptr_atomic_load_seq_cst, result = recv->elem, need_atomic_int = true;
        else if (m == "atomic_store_seq_cst") b = BMethod::ptr_atomic_store_seq_cst, param = recv->elem, need_mut = true, need_atomic_int = true;
        else if (m == "atomic_exchange_acq_rel") b = BMethod::ptr_atomic_exchange_acq_rel, param = recv->elem, result = recv->elem, need_mut = true, need_atomic_int = true;
        else if (m == "atomic_cas_seen_acq_rel") b = BMethod::ptr_atomic_cas_seen_acq_rel, param = recv->elem, param2 = recv->elem, result = recv->elem, need_mut = true, need_atomic_int = true;
        else if (m == "atomic_fetch_sub_relaxed") b = BMethod::ptr_atomic_fetch_sub_relaxed, param = recv->elem, result = recv->elem, need_mut = true, need_atomic_int = true;
        else if (m == "atomic_fetch_sub_acq_rel") b = BMethod::ptr_atomic_fetch_sub_acq_rel, param = recv->elem, result = recv->elem, need_mut = true, need_atomic_int = true;
        else if (m == "atomic_fetch_or_acq_rel") b = BMethod::ptr_atomic_fetch_or_acq_rel, param = recv->elem, result = recv->elem, need_mut = true, need_atomic_int = true;
        else if (m == "atomic_fetch_and_acq_rel") b = BMethod::ptr_atomic_fetch_and_acq_rel, param = recv->elem, result = recv->elem, need_mut = true, need_atomic_int = true;
        else if (m == "is_null") b = BMethod::ptr_is_null, result = T.bool_;
        else if (m == "addr") b = BMethod::ptr_addr, result = T.usize;
        else if (m == "to_box") b = BMethod::ptr_to_box, result = T.box_of(recv->elem);
        else if (m == "cast" || m == "to_fn") b = m == "cast" ? BMethod::ptr_cast : BMethod::ptr_to_fn;
        if (b == BMethod::none) {
            error(e->callee->span, name_of(recv) + " has no method " + q(m));
            check_args(e);
            return T.error;
        }
        // CLX-332, CLX-333: `p.cast<T>()` points at the same address as a `T`, and `p.to_fn<F>()` is
        // the C function at it, as `extern "C" fn` type `F`, such as what `dlsym` gives.
        Expr* callee = e->callee;
        if (b == BMethod::ptr_cast || b == BMethod::ptr_to_fn) {
            const char* example = b == BMethod::ptr_cast ? "`p.cast<i32>()`" : "`p.to_fn<extern \"C\" fn(i32) -> i32>()`";
            if (callee->parts->type_args.size() != 1) {
                error(callee->span, q(m) + " takes one generic argument, the type: " + example);
                check_args(e);
                return T.error;
            }
            Type* to = resolve_type(callee->parts->type_args[0], true);
            if (is_bad(to)) {
                check_args(e);
                return T.error;
            }
            if (b == BMethod::ptr_cast) {
                if (to->kind == TypeKind::unit || to->kind == TypeKind::never) {
                    error(callee->parts->type_args[0]->span, "a pointer can't point to " + name_of(to) + "; point to a `u8`");
                    return T.error;
                }
                result = T.pointer_of(to, recv->is_const);
            } else {
                if (to->kind != TypeKind::fn_ || !to->c_abi) {
                    error(callee->parts->type_args[0]->span, "`to_fn` makes a C function's address, so its type is an `extern \"C\" fn(...)`, "
                                                      "not " + a_type(to));
                    return T.error;
                }
                result = to;
            }
        } else if (!callee->parts->type_args.empty()) {
            error(callee->parts->type_args[0]->span, q(m) + " isn't generic");
            return T.error;
        }
        e->bmethod = b;
        std::size_t want = param2 ? 2 : (param ? 1 : 0);
        if (e->args.size() != want) {
            const char* msg = want == 2 ? "two arguments" : (want == 1 ? "one argument" : "no arguments");
            error(e->span, q(m) + " takes " + msg);
            check_args(e);
            return T.error;
        }
        for (std::size_t i = 0; i < e->args.size(); i++) {
            Arg& a = e->args[i];
            if (a.name || a.is_mut) error(a.span, "this argument can't be named or `mut`");
            check(a.value, i == 0 ? param : param2);
        }
        if (need_copy && !is_copy(recv->elem)) {
            error(e->callee->span, q(m) + " copies the value, so it needs a `Copy` type, and " + name_of(recv->elem) +
                                       " owns memory");
            return T.error;
        }
        if (need_atomic_int && recv->elem->kind != TypeKind::int_) {
            error(e->callee->span, q(m) + " needs a pointer to an integer type, not " + a_type(recv));
            return T.error;
        }
        if (need_mut && recv->is_const) {
            error(e->callee->span, "can't write through " + name_of(recv) + "; that needs a `*` pointer, such as " +
                                       q("as_mut_ptr()") + " gives");
            return T.error;
        }
        // `p.to_box()` takes back the value a box's `into_ptr` gave, which owns it again (CLX-333).
        if (b == BMethod::ptr_to_box && recv->is_const) {
            error(e->callee->span, "`to_box` takes back what `into_ptr` gave, a " + q("*" + std::string(recv->elem->name)) +
                                       ", not " + a_type(recv));
            return T.error;
        }
        return result;
    }

    // `f32x4(a, b, c, d)`: lane constructor for an explicit SIMD vector (CLX-710).
    Type* simd_construct(Expr* e, Type* t) {
        e->call = CallKind::builtin_method;
        e->bmethod = BMethod::simd_new;
        if (e->args.size() != t->length) {
            error(e->span, name_of(t) + " takes " + std::to_string(t->length) + " lane values");
            check_args(e);
            return T.error;
        }
        for (Arg& a : e->args) {
            if (a.name || a.is_mut) error(a.span, "this argument can't be named or `mut`");
            check(a.value, t->elem);
        }
        return t;
    }

    // Static constructors and operations on SIMD vector types (`f32x8.splat(x)`, `f32x8.load(p)`, etc.).
    Type* simd_static(Expr* e, Type* t) {
        std::string_view m = text(e->callee->member);
        e->call = CallKind::builtin_method;
        if (!e->callee->parts->type_args.empty()) {
            error(e->callee->parts->type_args[0]->span, q(m) + " isn't generic");
            check_args(e);
            return T.error;
        }
        if (m == "zero") {
            e->bmethod = BMethod::simd_zero;
            if (!e->args.empty()) {
                error(e->span, "`zero` takes no arguments");
                check_args(e);
                return T.error;
            }
            return t;
        }
        if (m == "splat") {
            e->bmethod = BMethod::simd_splat;
            if (e->args.size() != 1) {
                error(e->span, "`splat` takes one argument");
                check_args(e);
                return T.error;
            }
            if (e->args[0].name || e->args[0].is_mut) error(e->args[0].span, "this argument can't be named or `mut`");
            check(e->args[0].value, t->elem);
            return t;
        }
        if (m == "from_halves") {
            Type* half = T.simd_half_of(t);
            if (!half) {
                error(e->callee->span, "`from_halves` is for 256-bit SIMD vectors, not " + name_of(t));
                check_args(e);
                return T.error;
            }
            e->bmethod = BMethod::simd_from_halves;
            if (e->args.size() != 2) {
                error(e->span, "`from_halves` takes two " + name_of(half) + " arguments");
                check_args(e);
                return T.error;
            }
            for (Arg& a : e->args) {
                if (a.name || a.is_mut) error(a.span, "this argument can't be named or `mut`");
                check(a.value, half);
            }
            return t;
        }
        if (m == "load") {
            if (unsafe_depth_ == 0) {
                error(e->callee->span, "loading a SIMD vector from a raw pointer needs `unsafe`");
                check_args(e);
                return T.error;
            }
            unsafe_used_ = true;
            e->bmethod = BMethod::simd_load;
            if (e->args.size() != 1) {
                error(e->span, "`load` takes one pointer argument");
                check_args(e);
                return T.error;
            }
            if (e->args[0].name || e->args[0].is_mut) error(e->args[0].span, "this argument can't be named or `mut`");
            check(e->args[0].value, T.pointer_of(t->elem, true));
            return t;
        }
        if (m == "load_array") {
            e->bmethod = BMethod::simd_load_array;
            if (e->args.size() != 1) {
                error(e->span, "`load_array` takes one array argument");
                check_args(e);
                return T.error;
            }
            if (e->args[0].name || e->args[0].is_mut) error(e->args[0].span, "this argument can't be named or `mut`");
            check(e->args[0].value, T.array_of(t->elem, t->length));
            return t;
        }
        if (m == "from_bits" && is_simd_float(t)) {
            e->bmethod = BMethod::simd_from_bits;
            if (e->args.size() != 1) {
                error(e->span, "`from_bits` takes one argument");
                check_args(e);
                return T.error;
            }
            if (e->args[0].name || e->args[0].is_mut) error(e->args[0].span, "this argument can't be named or `mut`");
            check(e->args[0].value, T.simd_unsigned_of(t));
            return t;
        }
        if (m == "load_u8" && (t == T.i32x8 || t == T.i32x4 || t == T.i16x16 || t == T.i16x8)) {
            if (unsafe_depth_ == 0) {
                error(e->callee->span, "loading bytes from a raw pointer needs `unsafe`");
                check_args(e);
                return T.error;
            }
            unsafe_used_ = true;
            e->bmethod = BMethod::simd_load_u8;
            if (e->args.size() != 1) {
                error(e->span, "`load_u8` takes one `*const u8` argument");
                check_args(e);
                return T.error;
            }
            if (e->args[0].name || e->args[0].is_mut) error(e->args[0].span, "this argument can't be named or `mut`");
            check(e->args[0].value, T.pointer_of(T.u8, true));
            return t;
        }
        if (m == "from_u64_bytes" && t == T.i32x8) {
            e->bmethod = BMethod::simd_from_u64_bytes;
            if (e->args.size() != 1) {
                error(e->span, "`from_u64_bytes` takes one `u64` argument");
                check_args(e);
                return T.error;
            }
            if (e->args[0].name || e->args[0].is_mut) error(e->args[0].span, "this argument can't be named or `mut`");
            check(e->args[0].value, T.u64);
            return t;
        }
        if (m == "from_u32_bytes" && t == T.i32x4) {
            e->bmethod = BMethod::simd_from_u32_bytes;
            if (e->args.size() != 1) {
                error(e->span, "`from_u32_bytes` takes one `u32` argument");
                check_args(e);
                return T.error;
            }
            if (e->args[0].name || e->args[0].is_mut) error(e->args[0].span, "this argument can't be named or `mut`");
            check(e->args[0].value, T.u32);
            return t;
        }
        if (m == "shuffle") {
            e->bmethod = BMethod::simd_shuffle;
            std::size_t want = 2 + static_cast<std::size_t>(t->length);
            if (e->args.size() != want) {
                error(e->span, "`shuffle` on " + name_of(t) + " takes two vectors and " +
                                   std::to_string(t->length) + " constant lane indices");
                check_args(e);
                return T.error;
            }
            for (std::size_t i = 0; i < e->args.size(); i++) {
                Arg& a = e->args[i];
                if (a.name || a.is_mut) error(a.span, "this argument can't be named or `mut`");
                if (i < 2) {
                    check(a.value, t);
                } else {
                    Type* it = check(a.value, T.i32);
                    if (!is_bad(it)) {
                        if (!a.value->has_bits) {
                            error(a.value->span, "`shuffle` lane index must be a compile-time constant");
                        } else {
                            auto idx = static_cast<std::int64_t>(a.value->const_bits);
                            if (idx < 0 || static_cast<std::uint64_t>(idx) >= t->length * 2) {
                                error(a.value->span, "`shuffle` lane index " + std::to_string(idx) + " is out of range (0 to " +
                                                         std::to_string(t->length * 2 - 1) + ")");
                            }
                        }
                    }
                }
            }
            return t;
        }
        error(e->callee->span, name_of(t) + " has no function " + q(m));
        check_args(e);
        return T.error;
    }

    // Instance methods on SIMD vector values (CLX-710).
    Type* simd_method(Expr* e, Type* recv) {
        std::string_view m = text(e->callee->member);
        e->call = CallKind::builtin_method;
        Expr* callee = e->callee;
        if (m == "bitcast") {
            if (callee->parts->type_args.size() != 1) {
                error(callee->span, "`bitcast` takes one generic SIMD type argument, such as `v.bitcast<i32x8>()`");
                check_args(e);
                return T.error;
            }
            if (!e->args.empty()) {
                error(e->span, "`bitcast` takes no arguments");
                check_args(e);
                return T.error;
            }
            Type* to = resolve_type(callee->parts->type_args[0]);
            if (is_bad(to)) return T.error;
            if (!is_simd(to) || simd_bytes(to) != simd_bytes(recv)) {
                error(callee->parts->type_args[0]->span, "`bitcast` needs a SIMD type of the same byte size (" +
                                                      std::to_string(simd_bytes(recv)) + " bytes), not " + a_type(to));
                return T.error;
            }
            e->bmethod = BMethod::simd_bitcast;
            return to;
        }
        if (!callee->parts->type_args.empty()) {
            error(callee->parts->type_args[0]->span, q(m) + " isn't generic");
            check_args(e);
            return T.error;
        }
        if (m == "select") {
            if (!is_simd_int(recv)) {
                error(callee->span, "`select` is called on an integer mask vector, not " + a_type(recv));
                check_args(e);
                return T.error;
            }
            if (e->args.size() != 2) {
                error(e->span, "`select` takes two arguments: `mask.select(when_true, when_false)`");
                check_args(e);
                return T.error;
            }
            for (Arg& a : e->args) {
                if (a.name || a.is_mut) error(a.span, "this argument can't be named or `mut`");
            }
            Type* a = check(e->args[0].value, nullptr);
            if (is_bad(a)) {
                check(e->args[1].value, nullptr);
                return T.error;
            }
            if (!is_simd(a) || a->length != recv->length || a->bits != recv->bits) {
                error(e->args[0].value->span, "`select` needs SIMD vectors with " + std::to_string(recv->length) +
                                                  " lanes of " + std::to_string(recv->bits) + " bits, not " + a_type(a));
                check(e->args[1].value, nullptr);
                return T.error;
            }
            check(e->args[1].value, a);
            e->bmethod = BMethod::simd_select;
            return a;
        }

        BMethod b = BMethod::none;
        Type* p0 = nullptr;
        Type* p1 = nullptr;
        Type* result = recv;
        bool need_unsafe = false;
        Type* mask_t = T.simd_mask_of(recv);

        if (m == "store") b = BMethod::simd_store, p0 = T.pointer_of(recv->elem, false), result = T.unit, need_unsafe = true;
        else if (m == "to_array") b = BMethod::simd_to_array, result = T.array_of(recv->elem, recv->length);
        else if (m == "lo" && T.simd_half_of(recv)) b = BMethod::simd_lo, result = T.simd_half_of(recv);
        else if (m == "hi" && T.simd_half_of(recv)) b = BMethod::simd_hi, result = T.simd_half_of(recv);
        else if (m == "with") b = BMethod::simd_with, p0 = T.usize, p1 = recv->elem, result = recv;
        else if (m == "abs" && (is_simd_float(recv) || recv->is_signed)) b = BMethod::simd_abs;
        else if (m == "sqrt" && is_simd_float(recv)) b = BMethod::simd_sqrt;
        else if (m == "floor" && is_simd_float(recv)) b = BMethod::simd_floor;
        else if (m == "ceil" && is_simd_float(recv)) b = BMethod::simd_ceil;
        else if (m == "rint" && is_simd_float(recv)) b = BMethod::simd_rint;
        else if (m == "mul_add" && is_simd_float(recv)) b = BMethod::simd_mul_add, p0 = recv, p1 = recv;
        else if (m == "min") b = BMethod::simd_min, p0 = recv;
        else if (m == "max") b = BMethod::simd_max, p0 = recv;
        else if (m == "fast_min" && is_simd_float(recv)) b = BMethod::simd_fast_min, p0 = recv;
        else if (m == "fast_max" && is_simd_float(recv)) b = BMethod::simd_fast_max, p0 = recv;
        else if (m == "clamp") b = BMethod::simd_clamp, p0 = recv, p1 = recv;
        else if (m == "eq") b = BMethod::simd_eq, p0 = recv, result = mask_t;
        else if (m == "ne") b = BMethod::simd_ne, p0 = recv, result = mask_t;
        else if (m == "lt") b = BMethod::simd_lt, p0 = recv, result = mask_t;
        else if (m == "le") b = BMethod::simd_le, p0 = recv, result = mask_t;
        else if (m == "gt") b = BMethod::simd_gt, p0 = recv, result = mask_t;
        else if (m == "ge") b = BMethod::simd_ge, p0 = recv, result = mask_t;
        else if (m == "movemask") b = BMethod::simd_movemask, result = T.u32;
        else if (m == "any" && is_simd_int(recv)) b = BMethod::simd_any, result = T.bool_;
        else if (m == "all" && is_simd_int(recv)) b = BMethod::simd_all, result = T.bool_;
        else if (m == "permute" && (recv == T.f32x8 || recv == T.i32x8 || recv == T.u32x8)) b = BMethod::simd_permute, p0 = T.i32x8;
        else if (m == "madd" && (recv == T.i16x16 || recv == T.i16x8)) b = BMethod::simd_madd, p0 = recv, result = recv == T.i16x16 ? T.i32x8 : T.i32x4;
        else if (m == "reduce_add") b = BMethod::simd_reduce_add, result = recv->elem;
        else if (m == "reduce_min") b = BMethod::simd_reduce_min, result = recv->elem;
        else if (m == "reduce_max") b = BMethod::simd_reduce_max, result = recv->elem;
        else if (m == "to_bits" && is_simd_float(recv)) b = BMethod::simd_to_bits, result = T.simd_unsigned_of(recv);
        else if (m == "to_f32x4" && (recv == T.f64x4 || recv == T.i32x4 || recv == T.u32x4)) b = BMethod::simd_to_f32x4, result = T.f32x4;
        else if (m == "to_f64x4" && (recv == T.f32x4 || recv == T.i32x4 || recv == T.u32x4)) b = BMethod::simd_to_f64x4, result = T.f64x4;
        else if (m == "to_f32x8" && (recv == T.i32x8 || recv == T.u32x8)) b = BMethod::simd_to_f32x8, result = T.f32x8;
        else if (m == "to_f64x2" && (recv == T.i64x2 || recv == T.u64x2)) b = BMethod::simd_to_f64x2, result = T.f64x2;
        else if (m == "trunc_i32x4" && (recv == T.f64x4 || recv == T.f32x4)) b = BMethod::simd_trunc_i32x4, result = T.i32x4;
        else if (m == "trunc_i32x8" && recv == T.f32x8) b = BMethod::simd_trunc_i32x8, result = T.i32x8;

        if (b == BMethod::none) {
            error(callee->span, name_of(recv) + " has no method " + q(m));
            check_args(e);
            return T.error;
        }
        if (need_unsafe) {
            if (unsafe_depth_ == 0) {
                error(callee->span, q(m) + " writes through a raw pointer, so it needs `unsafe`");
                check_args(e);
                return T.error;
            }
            unsafe_used_ = true;
        }
        e->bmethod = b;
        std::size_t want = p1 ? 2 : (p0 ? 1 : 0);
        if (e->args.size() != want) {
            const char* msg = want == 2 ? "two arguments" : (want == 1 ? "one argument" : "no arguments");
            error(e->span, q(m) + " takes " + msg);
            check_args(e);
            return T.error;
        }
        for (std::size_t i = 0; i < e->args.size(); i++) {
            Arg& a = e->args[i];
            if (a.name || a.is_mut) error(a.span, "this argument can't be named or `mut`");
            check(a.value, i == 0 ? p0 : p1);
        }
        if (b == BMethod::simd_with && e->args[0].value->has_bits && e->args[0].value->const_bits >= recv->length) {
            error(e->args[0].value->span, "index " + std::to_string(e->args[0].value->const_bits) + " is out of bounds for " + name_of(recv));
        }
        return result;
    }

    // `T.parse(text)`, `f64.from_bits(b)` and `String.from_utf8(bytes)`.
    // `u64.div_wide(high, low, by)`: the number whose high half is `high` and low half `low`,
    // divided by `by`, as the quotient and the remainder, the other way from `widening_mul`. It
    // panics when `by` isn't more than `high`, since the quotient wouldn't fit (CLX-102).
    Type* div_wide(Expr* e, Type* t) {
        e->call = CallKind::prim_static;
        e->prim = PrimMethod::div_wide;
        e->named_type = t;
        if (e->args.size() != 3) {
            error(e->span, q(std::string(t->name) + ".div_wide") + " takes three arguments: the high half, the low half, " +
                               "and what to divide by");
            check_args(e);
            return T.error;
        }
        bool ok = true;
        for (Arg& a : e->args) {
            if (a.name || a.is_mut) {
                error(a.span, "this argument can't be named or `mut`");
                ok = false;
            }
            if (is_bad(check(a.value, t))) ok = false;
        }
        return ok ? T.tuple_of({t, t}) : T.error;
    }

    // `T.parse_radix(text, radix)`: the text, a `str` or a `String`, and the base, a `u32`.
    Type* parse_radix(Expr* e, Type* t) {
        e->call = CallKind::prim_static;
        e->prim = PrimMethod::parse_radix;
        e->named_type = t;
        std::string what = q(std::string(t->name) + ".parse_radix");
        if (e->args.size() != 2) {
            error(e->span, what + " takes two arguments: the text, and the base, from 2 to 36");
            check_args(e);
            return T.error;
        }
        bool ok = true;
        for (Arg& a : e->args) {
            if (a.name || a.is_mut) {
                error(a.span, "this argument can't be named or `mut`");
                ok = false;
            }
        }
        Type* at = check(e->args[0].value, nullptr);
        if (is_bad(at)) {
            ok = false;
        } else if (at->kind != TypeKind::str && at->kind != TypeKind::string) {
            error(e->args[0].value->span, what + " takes a `str` or a `String` first, not " + a_type(at));
            ok = false;
        }
        if (is_bad(check(e->args[1].value, T.u32))) ok = false;
        return ok ? T.optional_of(t) : T.error;
    }

    Type* static_builtin(Expr* e, Type* t, PrimMethod pm, Type* param, Type* result) {
        std::string what = q(std::string(t->name) + "." + std::string(text(e->callee->member)) + "(...)");
        Expr* a = single_arg(e, what.c_str());
        if (!a) return T.error;
        e->call = CallKind::prim_static;
        e->prim = pm;
        e->named_type = t;
        Type* at = check(a, param);
        if (is_bad(at)) return T.error;
        if (!param && at->kind != TypeKind::str && at->kind != TypeKind::string) {
            error(a->span, what + " takes a `str` or a `String`, not " + a_type(at));
            return T.error;
        }
        return result;
    }

    // The method `m` of the number `recv`, with how many arguments it takes and their type, or
    // `none`.
    PrimMethod prim_of(Type* recv, std::string_view m, int& args, Type*& arg_type) const {
        PrimMethod pm = PrimMethod::none;
        args = 0;
        arg_type = recv;
        bool num = is_numeric(recv);
        if (m == "abs" && num) pm = PrimMethod::abs;
        else if (m == "min" && num) pm = PrimMethod::min, args = 1;
        else if (m == "max" && num) pm = PrimMethod::max, args = 1;
        else if (m == "is_nan" && is_float(recv)) pm = PrimMethod::is_nan;
        else if (m == "is_finite" && is_float(recv)) pm = PrimMethod::is_finite;
        else if (m == "is_infinite" && is_float(recv)) pm = PrimMethod::is_infinite;
        else if (m == "sqrt" && is_float(recv)) pm = PrimMethod::sqrt;
        else if (m == "floor" && is_float(recv)) pm = PrimMethod::floor;
        else if (m == "ceil" && is_float(recv)) pm = PrimMethod::ceil;
        else if (m == "rint" && is_float(recv)) pm = PrimMethod::rint;
        else if (m == "mul_add" && is_float(recv)) pm = PrimMethod::mul_add, args = 2;
        else if (m == "wrapping_add" && is_int(recv)) pm = PrimMethod::wrapping_add, args = 1;
        else if (m == "wrapping_sub" && is_int(recv)) pm = PrimMethod::wrapping_sub, args = 1;
        else if (m == "wrapping_mul" && is_int(recv)) pm = PrimMethod::wrapping_mul, args = 1;
        else if (m == "floor_div" && is_int(recv) && recv->is_signed) pm = PrimMethod::floor_div, args = 1;
        else if (m == "floor_mod" && is_int(recv) && recv->is_signed) pm = PrimMethod::floor_mod, args = 1;
        else if (m == "checked_add" && is_int(recv)) pm = PrimMethod::checked_add, args = 1;
        else if (m == "checked_sub" && is_int(recv)) pm = PrimMethod::checked_sub, args = 1;
        else if (m == "checked_mul" && is_int(recv)) pm = PrimMethod::checked_mul, args = 1;
        else if (m == "checked_div" && is_int(recv)) pm = PrimMethod::checked_div, args = 1;
        else if (m == "checked_rem" && is_int(recv)) pm = PrimMethod::checked_rem, args = 1;
        else if (m == "saturating_add" && is_int(recv)) pm = PrimMethod::saturating_add, args = 1;
        else if (m == "saturating_sub" && is_int(recv)) pm = PrimMethod::saturating_sub, args = 1;
        else if (m == "saturating_mul" && is_int(recv)) pm = PrimMethod::saturating_mul, args = 1;
        else if (m == "to_bits" && is_float(recv)) pm = PrimMethod::to_bits;
        else if (m == "total_cmp" && is_float(recv)) pm = PrimMethod::total_cmp, args = 1;
        else if (m == "rotate_left" && is_int(recv)) pm = PrimMethod::rotate_left, args = 1, arg_type = T.i32;
        else if (m == "rotate_right" && is_int(recv)) pm = PrimMethod::rotate_right, args = 1, arg_type = T.i32;
        else if (m == "trailing_zeros" && is_int(recv)) pm = PrimMethod::trailing_zeros;
        else if (m == "leading_zeros" && is_int(recv)) pm = PrimMethod::leading_zeros;
        else if (m == "count_ones" && is_int(recv)) pm = PrimMethod::count_ones;
        else if (m == "widening_mul" && is_int(recv) && !recv->is_signed && !recv->is_usize) pm = PrimMethod::widening_mul, args = 1;
        return pm;
    }

    Type* prim_method(Expr* e, Type* recv) {
        std::string_view m = text(e->callee->member);
        e->call = CallKind::prim_method;
        int args = 0;
        Type* arg_type = recv;
        PrimMethod pm = prim_of(recv, m, args, arg_type);
        if (pm == PrimMethod::none) {
            std::string hint;
            if (m == "widening_mul" && is_int(recv))
                hint = recv->is_usize ? "; it's for `u8`, `u16`, `u32` and `u64`, and `usize` can be 32 or 64 bits, so use `u64(n)`"
                                      : "; it's for `u8`, `u16`, `u32` and `u64`";
            else hint = conversion_hint(recv, m);
            error(e->callee->span, name_of(recv) + " has no method " + q(m) + hint);
            check_args(e);
            return T.error;
        }
        if (pm == PrimMethod::abs && is_int(recv) && !recv->is_signed) {
            error(e->callee->span, "an unsigned " + name_of(recv) + " is never negative; remove `.abs()`");
            return T.error;
        }
        e->prim = pm;
        if (static_cast<int>(e->args.size()) != args) {
            error(e->span, q(m) + " takes " + (args == 2 ? "two arguments" : args ? "one argument" : "no arguments"));
            check_args(e);
            return T.error;
        }
        for (Arg& a : e->args) {
            if (a.name || a.is_mut) error(a.span, "this argument can't be named or `mut`");
            check(a.value, arg_type);
        }
        if (pm == PrimMethod::is_nan || pm == PrimMethod::is_finite || pm == PrimMethod::is_infinite) return T.bool_;
        if (pm == PrimMethod::total_cmp) return ordering_type();
        if (pm == PrimMethod::to_bits) return recv->bits == 32 ? T.u32 : T.u64;
        if (pm >= PrimMethod::checked_add && pm <= PrimMethod::checked_rem) return T.optional_of(recv);
        if (pm == PrimMethod::widening_mul) return T.tuple_of({recv, recv});
        Expr* lhs = e->callee->lhs;
        if (pm == PrimMethod::trailing_zeros || pm == PrimMethod::leading_zeros || pm == PrimMethod::count_ones) {
            // Counted in the receiver's own width, as Java's numberOfTrailingZeros,
            // numberOfLeadingZeros and bitCount are, so 0 has as many zeros as the type has bits.
            if (lhs->has_bits) {
                int width = int_bits(recv);
                std::uint64_t v = width < 64 ? lhs->const_bits & ((std::uint64_t{1} << width) - 1) : lhs->const_bits;
                std::uint64_t n = 0;
                if (pm == PrimMethod::count_ones) {
                    for (int i = 0; i < width; i++) n += (v >> i) & 1;
                } else if (pm == PrimMethod::trailing_zeros) {
                    while (n < std::uint64_t(width) && !((v >> n) & 1)) n++;
                } else {
                    while (n < std::uint64_t(width) && !((v >> (width - 1 - n)) & 1)) n++;
                }
                set_int(e, T.i32, n);
            }
            return T.i32;
        }
        if (args == 1 && lhs->has_bits && e->args[0].value->has_bits && is_int(recv)) {
            if (pm == PrimMethod::wrapping_add) set_int(e, recv, lhs->const_bits + e->args[0].value->const_bits);
            else if (pm == PrimMethod::wrapping_sub) set_int(e, recv, lhs->const_bits - e->args[0].value->const_bits);
            else if (pm == PrimMethod::wrapping_mul) set_int(e, recv, lhs->const_bits * e->args[0].value->const_bits);
        }
        return recv;
    }

    // --- after the bodies ----------------------------------------------------------------------

    // Puts the types C needs defined in an order where each comes after the types it holds by
    // value, and rejects a struct or enum that holds itself.
    void order_types() {
        std::unordered_map<Type*, int> state;  // 1 visiting, 2 done
        std::vector<Type*> later;
        std::unordered_set<const Item*> reported;
        // Generic declarations are walked too, to find a type that holds itself, but only closed
        // types are emitted.
        auto visit = [&](auto& self, Type* t) -> void {
            switch (t->kind) {
                case TypeKind::struct_: case TypeKind::array: case TypeKind::enum_: case TypeKind::optional:
                case TypeKind::tuple: case TypeKind::list: case TypeKind::deque: case TypeKind::map: case TypeKind::set:
                case TypeKind::fn_: case TypeKind::dyn: case TypeKind::slot_map: break;
                default: return;
            }
            int& st = state[t];
            if (st == 2) return;
            if (t->kind == TypeKind::dyn) {
                // Two addresses: its table's types, which name what its functions take, come
                // after every other type.
                st = 2;
                if (!t->open) prog_.type_order.push_back(t);
                return;
            }
            if (t->kind == TypeKind::fn_) {
                // It needs only the declarations of what it takes and gives, but its C type names
                // the function types among them, so those come first (D122).
                st = 2;
                auto fns = [&](auto& walk, Type* x) -> void {
                    if (x->kind == TypeKind::fn_) {
                        self(self, x);
                    } else if (x->kind == TypeKind::optional || x->kind == TypeKind::array) {
                        walk(walk, x->elem);
                    } else if (x->kind == TypeKind::tuple) {
                        for (Type* y : x->elems) walk(walk, y);
                    }
                };
                for (Type* p : t->elems) fns(fns, p);
                fns(fns, t->elem);
                if (!t->open) prog_.type_order.push_back(t);
                return;
            }
            if (t->kind == TypeKind::list || t->kind == TypeKind::deque || t->kind == TypeKind::map || t->kind == TypeKind::set ||
                t->kind == TypeKind::slot_map) {
                // Its elements are behind a pointer, so it needs only their declaration. A map's
                // `(K, V)`, which its functions read, is ordered once everything else is, and so is
                // a slot map's value, which its slots hold.
                st = 2;
                if (!t->open) prog_.type_order.push_back(t);
                if (t->kind == TypeKind::map) later.push_back(t->entry);
                if (t->kind == TypeKind::slot_map) later.push_back(t->elem);
                return;
            }
            if (st == 1) {
                if (t->kind == TypeKind::struct_ || t->kind == TypeKind::enum_) {
                    const Item* owner = t->generic ? t->generic : t->item;
                    if (reported.insert(owner).second) {
                        error(owner->name_span, q(text(owner->name)) + " holds itself, so it would have no end; hold it "
                                                "through a `Box`, which keeps it on the heap: " + q("Box<" + std::string(text(owner->name)) + ">"));
                    }
                }
                return;
            }
            st = 1;
            if (t->kind == TypeKind::array || t->kind == TypeKind::optional) {
                self(self, t->elem);
            } else if (t->kind == TypeKind::tuple) {
                for (Type* x : t->elems) self(self, x);
            } else if (t->kind == TypeKind::struct_) {
                for (const FieldDecl& f : t->item->fields) {
                    if (f.resolved) self(self, f.resolved);
                }
            } else {
                for (const VariantDecl& v : t->item->variants) {
                    for (Type* x : v.types) self(self, x);
                }
            }
            state[t] = 2;
            if (!t->open) prog_.type_order.push_back(t);
        };
        for (Item* s : structs_) visit(visit, s->declared);
        for (Item* e : enums_) visit(visit, e->declared);
        if (ordering_item_ && S_.ordering_used.load(std::memory_order_relaxed)) visit(visit, ordering_item_->declared);
        for (std::size_t i = 0; i < instances_.size(); i++) visit(visit, instances_[i]);
        for (Type* a : T.compounds()) visit(visit, a);
        for (Type* f : T.fn_types()) visit(visit, f);
        for (std::size_t i = 0; i < later.size(); i++) visit(visit, later[i]);
    }

    void capture_used_refs() {
        std::vector<Module*> target_mods;
        for (Module* mod : prog_.modules) {
            if (S_.incr->capture_used_refs_for.count(mod)) target_mods.push_back(mod);
        }
        if (target_mods.empty()) return;
        std::vector<std::vector<std::pair<std::string, std::vector<std::string>>>> per_mod(target_mods.size());
        auto run_mod = [&](std::size_t mi) {
            Module* mod = target_mods[mi];
            auto& out_pairs = per_mod[mi];
            Scope* sc = scopes_.at(mod).get();
            std::unordered_set<Name> interesting;
            for (const auto& [n, _] : sc->imports) interesting.insert(n);
            for (const auto& [n, _] : sc->modules) interesting.insert(n);
            for (const auto& [n, it] : sc->items) {
                if (!it->is_pub) interesting.insert(n);
            }
            auto collect_fn = [&](Item* f) {
                if (!f->body || f->body_skipped || !f->type_params.empty() || f->c_name.empty()) return;
                std::unordered_set<std::string> refs;
                auto note_name = [&](Name n) {
                    if (!n) return;
                    if (interesting.count(n)) refs.emplace(text(n));
                    if (auto qn = qualified_.find(n); qn != qualified_.end()) {
                        if (interesting.count(qn->second.alias)) refs.emplace(text(qn->second.alias));
                    }
                };
                auto note_item = [&](const Item* it) {
                    if (!it) return;
                    if (it->origin) it = it->origin;
                    if (it->module == mod && !it->is_pub) {
                        if (!it->c_name.empty()) refs.emplace(it->c_name);
                        if (it->name) refs.emplace(text(it->name));
                    }
                };
                auto walk_type = [&](auto& self, const TypeExpr* t) -> void {
                    if (!t) return;
                    if (!t->path.parts.empty()) note_name(t->path.parts[0]);
                    for (const TypeExpr* a : t->args) self(self, a);
                    self(self, t->inner);
                    self(self, t->error);
                };
                auto walk_pat = [&](auto& self, const Pattern* p) -> void {
                    if (!p) return;
                    if (!p->path.parts.empty()) note_name(p->path.parts[0]);
                    for (const Pattern* e : p->elems) self(self, e);
                    for (const FieldPattern& fp : p->fields) self(self, fp.pattern);
                };
                auto walk_block = [&](auto& self_b, auto& self_e, const Block* b) -> void {
                    if (!b) return;
                    for (const Stmt* s : b->stmts) {
                        walk_pat(walk_pat, s->pattern);
                        walk_type(walk_type, s->type);
                        if (s->value) self_e(self_e, s->value);
                        if (s->target) self_e(self_e, s->target);
                        if (s->else_) self_e(self_e, s->else_);
                        if (s->else_block) self_b(self_b, self_e, s->else_block);
                        if (s->cond) self_e(self_e, s->cond);
                        if (s->body) self_b(self_b, self_e, s->body);
                        if (s->pool) self_e(self_e, s->pool);
                    }
                    if (b->tail) self_e(self_e, b->tail);
                };
                auto walk_expr = [&](auto& self_e, const Expr* e) -> void {
                    if (!e) return;
                    if (e->item) note_item(e->item);
                    if (e->named_type && (e->named_type->kind == TypeKind::struct_ || e->named_type->kind == TypeKind::enum_)) {
                        note_item(e->named_type->generic ? e->named_type->generic : e->named_type->item);
                    }
                    if (!e->path.parts.empty()) note_name(e->path.parts[0]);
                    if (!e->parts->type_path.parts.empty()) note_name(e->parts->type_path.parts[0]);
                    for (const TypeExpr* ta : e->parts->type_args) walk_type(walk_type, ta);
                    for (const Param& p : e->parts->params) walk_type(walk_type, p.type);
                    walk_pat(walk_pat, e->parts->let_pattern);
                    for (const MatchArm& a : e->parts->arms) walk_pat(walk_pat, a.pattern);
                    each_child(const_cast<Expr*>(e),
                               [&](Expr* ch) { self_e(self_e, ch); },
                               [&](Block* bl) { walk_block(walk_block, self_e, bl); });
                };
                walk_block(walk_block, walk_expr, f->body);
                std::vector<std::string> out(refs.begin(), refs.end());
                std::sort(out.begin(), out.end());
                out_pairs.emplace_back(std::string(f->c_name), std::move(out));
            };
            for (Item* it : mod->items) {
                if (it->kind == ItemKind::fn) collect_fn(it);
                else if (it->kind == ItemKind::impl && it->type_params.empty()) {
                    for (Item* m : it->members) {
                        if (m->kind == ItemKind::fn) collect_fn(m);
                    }
                }
            }
        };
        unsigned nt = target_mods.size() >= 4 ? std::min<unsigned>(static_cast<unsigned>(target_mods.size()), job_count()) : 1;
        if (nt <= 1) {
            for (std::size_t i = 0; i < target_mods.size(); i++) run_mod(i);
        } else {
            std::atomic<std::size_t> next{0};
            worker_pool_.run(nt, [&](unsigned) {
                for (;;) {
                    std::size_t i = next.fetch_add(1, std::memory_order_relaxed);
                    if (i >= target_mods.size()) break;
                    run_mod(i);
                }
            });
        }
        for (auto& vec : per_mod) {
            for (auto& [k, v] : vec) S_.incr->fn_used_refs.emplace(std::move(k), std::move(v));
        }
    }

    void check_unused_items() {
        if (S_.incr && !S_.incr->seeded_used_names.empty()) {
            for (const auto& [mod, seeded] : S_.incr->seeded_used_names) {
                auto sc_it = scopes_.find(mod);
                if (sc_it == scopes_.end()) continue;
                Scope* sc = sc_it->second.get();
                for (auto& [n, imp] : sc->imports) {
                    if (seeded.count(std::string(text(n)))) imp.used = true;
                }
                for (auto& [n, imp] : sc->modules) {
                    if (seeded.count(std::string(text(n)))) imp.used = true;
                }
                for (auto& [n, it] : sc->items) {
                    if (seeded.count(std::string(text(n))) || (!it->c_name.empty() && seeded.count(std::string(it->c_name)))) {
                        it->used = true;
                    }
                }
                for (Item* it : mod->items) {
                    if (it->kind == ItemKind::impl) {
                        for (Item* m : it->members) {
                            if (!m->c_name.empty() && seeded.count(std::string(m->c_name))) m->used = true;
                        }
                    } else if (it->kind == ItemKind::extern_block) {
                        for (Item* m : it->members) {
                            if (seeded.count(std::string(text(m->name)))) m->used = true;
                        }
                    }
                }
            }
        }
        for (const auto& info : impl_infos_) {
            if (info->impl->module && info->impl->module->is_stub) continue;
            if (S_.incr && S_.incr->seeded_used_names.count(info->impl->module)) continue;
            if (!info->iface || info->used || info->iface->is_pub) continue;
            const Item* owner = info->self->generic ? info->self->generic : info->self->item;
            if (owner && owner->is_pub) continue;
            error(info->impl->self_type->span, "this impl of " + q(iface_text(info->iface)) + " for " + name_of(info->self) +
                                                   " is never used");
        }
        for (const auto& [m, scope] : scopes_) {
            if (m->is_stub) continue;
            bool wasm = is_wasm(S_.target);
            for (const auto& [n, imp] : scope->imports) {
                if (wasm && imp.item && imp.item->module && !wasm_os_module_reason(module_name(imp.item->module)).empty()) continue;
                if (!imp.used) error(imp.span, q(text(n)) + " is imported but never used");
            }
            for (const auto& [n, imp] : scope->modules) {
                if (wasm && imp.module && !wasm_os_module_reason(module_name(imp.module)).empty()) continue;
                // One with functions for C is in the program for those, whoever names them.
                if (imp.module && std::any_of(prog_.c_exports.begin(), prog_.c_exports.end(),
                                              [&](const Item* f) { return f->module == imp.module; })) {
                    continue;
                }
                if (!imp.used) error(imp.span, q(text(n)) + " is imported but never used");
            }
        }
        for (Module* mod : prog_.modules) {
            if (mod->is_stub) continue;
            for (Item* it : mod->items) {
                if (it->kind == ItemKind::extern_block) {
                    for (Item* m : it->members) {
                        if (m->kind == ItemKind::fn && !m->is_pub && !m->used) {
                            error(m->name_span, "function " + q(text(m->name)) + " is never used");
                        }
                    }
                    continue;
                }
                if (it->kind == ItemKind::impl) {
                    for (Item* m : it->members) {
                        if (m->kind == ItemKind::fn && !m->is_pub && !m->used && m->impl_type && !m->interface_item) {
                            error(m->name_span, "function " + q(text(m->name)) + " is never used");
                        }
                    }
                    continue;
                }
                if (it->is_pub || it->used) continue;
                if (it->kind == ItemKind::fn && text(it->name) == "main" && mod == prog_.modules.back()) continue;
                if (it->kind == ItemKind::fn || is_type_item(it) || it->kind == ItemKind::const_ || it->kind == ItemKind::interface ||
                    it->kind == ItemKind::type_alias) {
                    if (it->kind == ItemKind::fn && !it->body && !it->is_extern) continue;
                    error(it->name_span, std::string(item_kind(it)) + " " + q(text(it->name)) + " is never used");
                }
            }
        }
    }

    // What `Generated.require_use` asked for (CLX-713): each item named somewhere other than the
    // code the attribute generated with it, or the attribute's message at its use.
    void check_required_uses() {
        for (Module* mod : prog_.modules) {
            if (mod->is_stub) continue;
            for (Item* it : mod->items) {
                if (!it->require_message.empty() && !it->named_outside) error(it->require_at, std::string(it->require_message));
            }
        }
    }

    // --- attributes from libraries (D57, D124) ------------------------------------------------

    bool meta_type(const Type* t, std::string_view name) const {
        return t && (t->kind == TypeKind::struct_ || t->kind == TypeKind::enum_) && t->item && t->item->module &&
               module_name(t->item->module) == "std.meta" && text(t->item->name) == name;
    }

    // What an attribute's parameter after the declaration can be: what a use can give as a
    // literal, and the driver can pass.
    static bool attribute_param_type(const Type* t) {
        if (t->kind == TypeKind::string || t->kind == TypeKind::bool_ || t->kind == TypeKind::int_) return true;
        if (t->kind != TypeKind::enum_ || t->generic || t->has_data || !t->item) return false;
        return !t->item->variants.empty();
    }

    void check_attribute_fn(Item* f) {
        if (!f->generics.empty()) error(f->generics[0].span, "an attribute can't be generic");
        if (f->is_unsafe) error(f->name_span, "an attribute can't be `unsafe`: it runs while the compiler compiles");
        if (f->track_caller || f->exported) error(f->name_span, "an attribute runs while compiling, so it can't also be `@track_caller` or `@export`");
        const char* first = "an attribute's first parameter is the declaration it's on: a `StructDecl`, an `EnumDecl`, an `FnDecl` "
                            "or a `Decl`, from `std.meta`";
        if (f->params.empty() || !f->params[0].local) {
            error(f->name_span, first);
        } else {
            const Param& p = f->params[0];
            Type* t = p.local->type;
            if (!is_bad(t) && !(meta_type(t, "StructDecl") || meta_type(t, "EnumDecl") || meta_type(t, "FnDecl") ||
                                meta_type(t, "Decl"))) {
                error(p.type ? p.type->span : p.span, first);
            } else if (p.mode != ParamMode::read) {
                error(p.span, "an attribute looks at the declaration, so its first parameter isn't `mut` or `own`");
            }
        }
        for (std::size_t i = 1; i < f->params.size(); i++) {
            const Param& p = f->params[i];
            if (!p.local || is_bad(p.local->type)) continue;
            if (p.mode != ParamMode::read) {
                error(p.span, "an attribute's parameters are looked at, not `mut` or `own`");
            } else if (!attribute_param_type(p.local->type)) {
                error(p.type->span, "an attribute's parameters after the declaration are `String`, integers, `bool` and "
                                    "enums without data, which a use gives as literals");
            }
        }
        Type* r = f->result_type;
        if (is_bad(r)) return;
        Type* ok = r->is_result ? ok_type(r) : r;
        if (!meta_type(ok, "Generated")) {
            error(f->result ? f->result->span : f->name_span, "an attribute returns a `Generated`, from `std.meta`: the code it adds");
        }
        if (r->is_result && err_type(r)->kind != TypeKind::string) {
            error(f->error->span, "an attribute that can refuse a declaration fails with a `String`: the reason");
        }
    }

    // Each use of a library's attribute names a function marked `@attribute`, which the compiler
    // ran already. What's left is to find it as the module sees it, so its import counts as used,
    // and the names its arguments give, and to check what's on the fields.
    void check_attribute_uses() {
        std::unordered_map<const Item*, std::vector<const Item*>> on;
        for (const AttributeUse& u : attribute_uses_) {
            InModule in(*this, u.item);
            Name n = u.attr->name.parts.size() == 1 ? u.attr->name.parts[0] : Name{};
            Item* f = n ? find_item(n) : nullptr;
            std::string shown = "@" + dotted(u.attr->name.parts);
            if (!f) {
                error(u.attr->span, "there's no attribute " + q(shown) + " here: the compiler knows `@track_caller`, `@export` "
                                    "and `@attribute`, and the others are functions marked `@attribute`, imported as any function is");
                continue;
            }
            if (!f->is_attribute) {
                error(u.attr->span, q(text(n)) + " isn't an attribute: an attribute is a function marked `@attribute`");
                note(f->name_span, "it's declared here");
                continue;
            }
            on[u.item].push_back(f);
            u.item->used = true;  // the attribute read it
            for (const Arg& arg : u.attr->args) {
                const Expr* e = arg.value;
                if (e->kind == ExprKind::field && e->lhs && e->lhs->kind == ExprKind::name && e->lhs->path.parts.size() == 1) {
                    find_item(e->lhs->path.parts[0]);
                }
            }
        }
        for (const FieldAttribute& fa : field_attributes_) {
            std::string_view name = fa.attr->name.parts.size() == 1 ? text(fa.attr->name.parts[0]) : std::string_view();
            auto found = on.find(fa.item);
            if (found == on.end()) {
                error(fa.attr->span, "an attribute on a field is for the attribute on its " +
                                         std::string(fa.item->kind == ItemKind::enum_ ? "enum" : "struct") + " to read, and " +
                                         q(text(fa.item->name)) + " has none");
                continue;
            }
            bool read = false;
            std::string readers, names;
            for (const Item* f : found->second) {
                if (!readers.empty()) readers += " or ";
                readers += q("@" + std::string(text(f->name)));
                for (std::string_view r : attribute_reads_[f]) {
                    if (r == name) read = true;
                    names += (names.empty() ? "" : ", ") + q("@" + std::string(r));
                }
            }
            if (!read) {
                error(fa.attr->span, readers + " doesn't read " + q("@" + dotted(fa.attr->name.parts)) +
                                         (names.empty() ? std::string(", or any attribute on a field")
                                                        : "; the attributes it reads on fields are " + names));
            }
        }
    }

    std::string dotted(const Slice<Name>& parts) const {
        std::string s;
        for (std::size_t i = 0; i < parts.size(); i++) {
            if (i) s += '.';
            s += text(parts[i]);
        }
        return s;
    }

    // D123: the functions marked `@export`, which a library lists under their own names for the
    // program that opens it, with their types as function values, so the program can check it
    // asked for the type each has.
    void collect_exports() {
        std::unordered_map<std::string_view, Item*> by_name;
        for (Module* m : prog_.modules) {
            for (Item* f : m->items) {
                if (f->kind != ItemKind::fn || !f->exported) continue;
                f->used = true;
                std::string_view n = text(f->name);
                if (!f->type_params.empty()) {
                    error(f->name_span, "an `@export` function can't be generic: a program finds it by its name, which "
                                        "has one type");
                    continue;
                }
                if (f->track_caller) {
                    error(f->name_span, "an `@export` function can't be `@track_caller`: the program calls it through a "
                                        "function value, which can't say where it was called");
                    continue;
                }
                if (n.substr(0, 3) == "cx_") {
                    error(f->name_span, "names that start with `cx_` are the runtime's, so a library can't export one");
                    continue;
                }
                auto [pos, fresh] = by_name.emplace(n, f);
                if (!fresh) {
                    // Two in one module are one name defined twice, already reported.
                    if (pos->second->module != f->module) {
                        error(f->name_span, "a library exports one function named " + q(n) + ", and another module exports one too");
                        note(pos->second->name_span, "the other is here");
                    }
                    continue;
                }
                std::vector<Type*> params;
                std::vector<std::uint8_t> modes;
                bool bad = !f->result_type || is_bad(f->result_type);
                for (const Param& p : f->params) {
                    if (!p.local || is_bad(p.local->type)) {
                        bad = true;
                        break;
                    }
                    params.push_back(p.local->type);
                    modes.push_back(static_cast<std::uint8_t>(p.mode));
                }
                if (bad) continue;
                prog_.exports.push_back({f, T.fn_of(params, modes, f->result_type, f->is_unsafe)});
            }
        }
    }

    // CLX-333, CLX-334: the functions marked `@export_c`, in every module, which C calls by name
    // with the C ABI. Each takes and gives C types, can't fail, and has one C name in the program.
    void collect_c_exports() {
        for (Module* m : prog_.modules) {
            for (Item* f : m->items) {
                // One without a body has an error already, and no types.
                if (f->kind != ItemKind::fn || !f->export_c || !f->body) continue;
                const char* what = "an `@export_c` function";
                if (!f->type_params.empty()) {
                    error(f->name_span, std::string(what) + " can't be generic: C calls it by a name, which has one type");
                    continue;
                }
                if (f->track_caller) {
                    error(f->name_span, std::string(what) + " can't be `@track_caller`: C calls it, and C can't say where");
                    continue;
                }
                if (f->exported) {
                    error(f->name_span, "a function is `@export` for Calx programs or `@export_c` for C, not both; export one "
                                        "that calls the other");
                    continue;
                }
                if (f->error) {
                    error(f->error->span, std::string(what) + " can't fail, since C has no results; give back a number that "
                                                              "says how it went");
                    continue;
                }
                if (f->is_unsafe) {
                    error(f->name_span, std::string(what) + " can't be `unsafe`: C calls it, whatever it promises");
                    continue;
                }
                check_c_signature(f, what);
                if (f->result_type && f->result_type->kind == TypeKind::never) {
                    error(f->result->span, std::string(what) + " returns to C, so it can't return `never`");
                }
                check_on_panic(f);
                prog_.c_exports.push_back(f);
            }
        }
    }

    // CLX-736: the function marked `@on_load`, which a static or shared library runs as the
    // system loads it, once its runtime has started. It's the main module's, one at most, takes
    // nothing and gives nothing back, as nothing could give it anything or take what it gives.
    // Whether the build is a library that can run it is checked once `main` is found.
    void collect_on_load() {
        Module* main_mod = prog_.modules.empty() ? nullptr : prog_.modules.back();
        for (Module* m : prog_.modules) {
            for (Item* f : m->items) {
                if (f->kind != ItemKind::fn || !f->on_load) continue;
                const char* what = "an `@on_load` function";
                if (m != main_mod) {
                    error(f->name_span, "`@on_load` is for a function in the library's main file, which the library runs as "
                                        "it's loaded; call this one from there");
                    continue;
                }
                const char* other = f->export_c ? "@export_c" : f->exported ? "@export" : f->is_test ? "@test"
                                  : f->is_attribute ? "@attribute" : nullptr;
                if (other) {
                    error(f->name_span, std::string("a function is `@on_load` or `") + other + "`, not both; mark one that "
                                                                                             "calls the other");
                    continue;
                }
                if (!f->type_params.empty()) {
                    error(f->name_span, std::string(what) + " can't be generic: nothing gives it its types");
                    continue;
                }
                if (f->track_caller) {
                    error(f->name_span, std::string(what) + " can't be `@track_caller`: the library calls it as it's "
                                                              "loaded, from no place in Calx");
                    continue;
                }
                if (f->is_unsafe) {
                    error(f->name_span, std::string(what) + " can't be `unsafe`: the library calls it as it's loaded, "
                                                              "whatever it promises; use `unsafe { }` inside it");
                    continue;
                }
                if (f->error) {
                    error(f->error->span, std::string(what) + " can't fail, since nothing calls it that could take the "
                                                                "error; deal with it inside, or panic");
                    continue;
                }
                Type* rt = f->result_type;
                if (!f->params.empty() || (rt && rt->kind != TypeKind::unit && !is_bad(rt))) {
                    error(f->name_span, std::string(what) + " takes nothing and returns nothing: `fn " +
                                            std::string(text(f->name)) + "()`");
                    continue;
                }
                if (prog_.on_load) {
                    error(f->name_span, "a library has one `@on_load` function; call the others from it");
                    note(prog_.on_load->name_span, "the first is here");
                    continue;
                }
                prog_.on_load = f;
            }
        }
    }

    // CLX-332: `fn drop(mut self)` in an `impl` of a `@handle` struct, which runs when a value of
    // it is dropped, before what its fields own is freed. It's how a struct that holds a C library's
    // handle gives it back.
    void collect_drops() {
        for (Item* it : structs_) {
            if (it->origin) continue;
            Type* t = it->declared;
            if (!t) continue;
            std::vector<std::pair<Item*, ImplInfo*>> drops;
            auto found = impls_by_head_.find(head(t));
            if (found != impls_by_head_.end()) {
                for (ImplInfo* info : found->second) {
                    if (info->iface) continue;
                    for (Item* m : info->impl->members) {
                        if (m->kind == ItemKind::fn && text(m->name) == "drop") drops.emplace_back(m, info);
                    }
                }
            }
            for (auto [f, info] : drops) {
                f->used = true;  // it's meant to run whenever a value is dropped
                if (it->drop_fn) continue;  // a second one, which has its error as any function there twice does
                if (!it->is_handle) {
                    error(f->name_span, "only a `@handle` struct has a `drop` that runs by itself; mark " + q(text(it->name)) +
                                            " `@handle`, which also keeps it from being copied, or name the method otherwise");
                    continue;
                }
                bool shape = f->params.size() == 1 && f->params[0].is_self && f->params[0].mode == ParamMode::mut &&
                             !f->result && !f->error && f->generics.empty() && !f->is_unsafe;
                if (!shape) {
                    error(f->name_span, "a `@handle` struct's `drop` is `fn drop(mut self)`, which takes nothing else and "
                                        "returns nothing");
                    continue;
                }
                // Every value of the struct is dropped the same way, so its `drop` is there for all the
                // types the struct takes, not for one, or for those with a bound the struct doesn't ask for.
                it->drop_fn = f;
                if (!it->type_params.empty()) {
                    Subst s;
                    std::unordered_set<const Type*> seen;
                    bool all = unify(info->self, t, s, info->impl->type_params);
                    for (const Type* a : info->self->args) all = all && a->kind == TypeKind::param && seen.insert(a).second;
                    if (!all) {
                        error(f->name_span, "a generic struct's `drop` runs for every type it takes, so it goes in an `impl<" + params_text(it, false) +
                                                "> " + std::string(t->name) + "`, not in one for " + name_of(info->self));
                        continue;
                    }
                    if (!bounds_hold(info->impl->type_params, s)) {
                        error(f->name_span, "`drop` runs for every " + name_of(t) + ", so its `impl` can't have a bound " +
                                                q(text(it->name)) + " doesn't; give " + q(text(it->name)) + " the bound too");
                        continue;
                    }
                    drop_impls_.emplace(it, info);
                }
            }
        }
    }

    // The `drop` of a `@handle` struct, as it's written: for a generic one, not an instance's.
    static const Item* drop_of(const Type* t) { return (t->generic ? t->generic : t->item)->drop_fn; }

    // Gives each instance made since the last time of a generic struct that has a `drop` a copy of
    // it for its types, which nothing calls by name, so nothing else would make it. It's called when
    // no thread is checking, until checking those copies makes no more types. `less` is an order that
    // doesn't depend on which thread made a type first.
    template <typename Less>
    void make_drops(Less&& less) {
        if (drop_impls_.empty()) return;
        std::vector<Type*> made;
        for (; drops_made_ < instances_.size(); drops_made_++) {
            Type* t = instances_[drops_made_];
            if (t->kind == TypeKind::struct_ && !t->open && drop_impls_.count(t->generic)) made.push_back(t);
        }
        std::sort(made.begin(), made.end(), less);
        for (Type* t : made) {
            Item* f = t->generic->drop_fn;
            const ImplInfo* info = drop_impls_.at(t->generic);
            // A `drop` that makes a value of a bigger type of its own struct needs another, and so on.
            if (t->item->instance_depth >= 64) {
                if (deep_reported_.insert(t->generic).second) {
                    ctx_.diags.error(f->name_span, "the instances of " + q(text(t->generic->name)) + "'s `drop` never end: each one "
                                                   "needs another, with bigger types");
                }
                continue;
            }
            Subst s;
            unify(info->self, t, s, info->impl->type_params);
            std::vector<Type*> args;
            for (Type* p : f->type_params) args.push_back(s.at(p));
            Item* d = instance_fn(f, args, f->name_span);
            if (!d) continue;
            d->instance_depth = t->item->instance_depth + 1;
            t->item->drop_fn = d;
        }
    }

    // CLX-87: the main module's tests, which take nothing and return nothing, though they can
    // fail as `main` can. A test elsewhere is checked, and runs when its own file is tested.
    void collect_tests() {
        if (prog_.modules.empty()) return;
        Module* m = prog_.modules.back();
        for (Item* f : m->items) {
            if (f->kind != ItemKind::fn || !f->is_test) continue;
            std::string name = q(text(f->name));
            if (!f->type_params.empty()) {
                error(f->name_span, "the test " + name + " can't be generic");
                continue;
            }
            if (f->is_unsafe) error(f->name_span, "the test " + name + " can't be `unsafe`; use `unsafe { }` inside it");
            if (f->track_caller) error(f->name_span, "the test " + name + " can't be `@track_caller`, since no Calx code calls it");
            Type* rt = f->result_type;
            if (!f->params.empty() || (rt && rt->kind != TypeKind::unit && !(rt->is_result && ok_type(rt) == T.unit))) {
                error(f->name_span, "the test " + name + " takes no parameters and returns nothing, though it can fail: `fn " +
                                        std::string(text(f->name)) + "() ! E`");
                continue;
            }
            if (rt && rt->is_result && !is_bad(err_type(rt)) && !printable(err_type(rt))) {
                error(f->name_span, "the test " + name + " fails with " + a_type(err_type(rt)) +
                                        ", which can't be shown in a string" + lacking(err_type(rt), true));
                continue;
            }
            prog_.tests.push_back(f);
        }
    }

    // `calx check` takes a library too, so only a program must have a `main`. One that's there
    // is checked either way, so an editor shows what's wrong with it.
    // CLX-7: reject OS-only standard library modules and built-in OS types when targeting wasm32.
    // Direct imports in user modules fail immediately; transitive calls through dual-purpose
    // std modules (such as `std.nbt.read_file` or `std.hash.sha256_file` calling `std.fs`) fail
    // at the call site while leaving pure-computation parts (`std.nbt.encode`, `std.hash.sha256`)
    // usable on wasm32.
    static std::string_view wasm_os_module_reason(std::string_view mod) {
        if (mod == "std.fs") return "WebAssembly modules have no filesystem access";
        if (mod == "std.net" || mod.rfind("std.net.", 0) == 0) return "WebAssembly modules have no direct network socket access";
        if (mod == "std.process") return "WebAssembly modules can't spawn OS processes";
        if (mod == "std.thread" || mod == "std.schedule") return "WebAssembly modules have no OS threads";
        if (mod == "std.sync" || mod == "std.ring" || mod == "std.stage" || mod == "std.workers" || mod == "std.buffers") {
            return "WebAssembly modules have no OS threads";
        }
        if (mod == "std.http" || mod.rfind("std.http.", 0) == 0) return "WebAssembly modules have no direct network access";
        if (mod == "std.signal") return "WebAssembly modules have no OS signals";
        if (mod == "std.stacks") return "WebAssembly modules have no OS threads";
        if (mod == "std.probe") return "the runtime of a WebAssembly module doesn't count what it does";
        if (mod == "std.keyring") return "WebAssembly modules have no OS keyring";
        if (mod == "std.c") return "WebAssembly modules can't open native dynamic libraries";
        if (mod == "std.sqlite") return "SQLite isn't available when targeting `wasm32`";
        if (mod == "std.nbt.region") return "region files use `std.fs`, which isn't available when targeting `wasm32`";
        if (mod == "std.term") return "WebAssembly modules have no terminal";
        if (mod == "std.log") return "the logging runtime isn't available when targeting `wasm32`";
        if (mod == "std.crypto" || mod.rfind("std.crypto.", 0) == 0) return "the native cryptography runtime isn't available when targeting `wasm32`";
        if (mod == "std.opus") return "libopus isn't available when targeting `wasm32`";
        if (mod == "std.panic") return "panic hooks and isolation aren't available when targeting `wasm32`";
        if (mod == "std.model") return "it catches panics, which isn't available when targeting `wasm32`";
        if (mod == "std.plugin") return "plugin heaps and isolated calls aren't available when targeting `wasm32`";
        return {};
    }

    void check_wasm_restrictions(const std::vector<Module*>& modules) {
        auto is_std_mod = [&](const Module* m) {
            return !m || m->builtin || (!m->name.parts.empty() && text(m->name.parts[0]) == "std");
        };
        // 1. Reject direct imports of OS-only modules from non-std modules.
        for (const Module* m : modules) {
            if (is_std_mod(m)) continue;
            for (const Item* it : m->items) {
                if (it->kind != ItemKind::import || !it->imported) continue;
                std::string mn = module_name(it->imported);
                std::string_view why = wasm_os_module_reason(mn);
                if (!why.empty()) {
                    error(it->span, q(mn) + " isn't available when targeting `wasm32`: " + std::string(why));
                }
            }
        }
        // 2. Build direct call edges for all functions with bodies and find std functions that
        //    transitively reach an OS-only module.
        std::unordered_map<const Item*, std::vector<const Item*>> callees;
        std::unordered_map<const Item*, std::string> os_dep;
        auto collect_body = [&](const Item* f, auto&& on_expr) {
            if (!f->body) return;
            struct Walker {
                decltype(on_expr)& fn;
                void expr(Expr* e) {
                    if (!e) return;
                    fn(e);
                    each_child(e, [this](Expr* c) { expr(c); }, [this](Block* b) { block(b); });
                }
                void block(Block* b) {
                    if (!b) return;
                    for (Stmt* s : b->stmts) {
                        if (s->iter_next) expr(s->iter_next);
                    }
                    each_child(b, [this](Expr* c) { expr(c); }, [this](Block* cb) { block(cb); });
                }
            } w{on_expr};
            w.block(f->body);
        };
        for (const Item* f : prog_.fns) {
            if (!f->body) continue;
            std::string mn = f->module ? module_name(f->module) : std::string();
            if (!wasm_os_module_reason(mn).empty()) os_dep[f] = mn;
            std::vector<const Item*>& out = callees[f];
            collect_body(f, [&](Expr* e) {
                if (e->item && e->item->kind == ItemKind::fn) out.push_back(e->item);
                for (Item* df : e->parts->dyn_fns) if (df) out.push_back(df);
                if (e->type && e->type->kind == TypeKind::closure && e->type->item) out.push_back(e->type->item);
            });
        }
        bool changed = true;
        while (changed) {
            changed = false;
            for (const auto& [f, cs] : callees) {
                if (os_dep.count(f)) continue;
                for (const Item* g : cs) {
                    auto it = os_dep.find(g);
                    if (it != os_dep.end()) {
                        os_dep[f] = it->second;
                        changed = true;
                        break;
                    }
                    if (g->is_extern && g->module) {
                        std::string gmn = module_name(g->module);
                        if (!wasm_os_module_reason(gmn).empty()) {
                            os_dep[f] = gmn;
                            changed = true;
                            break;
                        }
                        if (is_std_mod(g->module) && text(g->name).rfind("cx_term_", 0) == 0) {
                            os_dep[f] = "std.term";
                            changed = true;
                            break;
                        }
                    }
                }
            }
        }
        // 3. Reject built-in OS types and transitive calls into OS-only modules from user code.
        for (const Item* f : prog_.fns) {
            if (!f->body || is_std_mod(f->module)) continue;
            collect_body(f, [&](Expr* e) {
                if (e->type) {
                    switch (e->type->kind) {
                        case TypeKind::thread:
                            error(e->span, "`Thread` isn't available when targeting `wasm32`: WebAssembly modules have no OS threads");
                            return;
                        case TypeKind::library:
                            error(e->span, "`Library` isn't available when targeting `wasm32`: WebAssembly modules can't open native libraries");
                            return;
                        case TypeKind::sender:
                        case TypeKind::receiver:
                            error(e->span, "`Sender` and `Receiver` aren't available when targeting `wasm32`: WebAssembly modules have no OS threads");
                            return;
                        default: break;
                    }
                }
                if (e->kind == ExprKind::call && e->item && e->item->kind == ItemKind::fn && is_std_mod(e->item->module)) {
                    auto it = os_dep.find(e->item);
                    if (it != os_dep.end()) {
                        std::string fn_mod = module_name(e->item->module);
                        if (fn_mod != it->second) {
                            error(e->span, q(fn_mod + "." + std::string(text(e->item->name))) + " uses " + q(it->second) +
                                               ", which isn't available when targeting `wasm32`");
                        }
                    }
                }
            });
        }
    }

    void find_main(Module* m, bool need_main) {
        auto& items = scopes_.at(m)->items;
        auto it = items.find(ctx_.names.intern("main"));
        if (it == items.end() || it->second->kind != ItemKind::fn) {
            if (need_main) error(Span{m->file, 0, 0}, "a program needs a `fn main()`");
            return;
        }
        Item* f = it->second;
        if (!f->type_params.empty()) {
            error(f->name_span, "`main` can't be generic");
            return;
        }
        if (f->is_unsafe) error(f->name_span, "`main` can't be `unsafe`");
        if (f->track_caller) error(f->name_span, "`main` can't be `@track_caller`, since no Calx code calls it");
        Type* rt = f->result_type;
        if (!f->params.empty() || (rt && rt->kind != TypeKind::unit && !(rt->is_result && ok_type(rt) == T.unit))) {
            error(f->name_span, "`main` takes no parameters and returns nothing, though it can fail: `fn main() ! E`");
        } else if (rt && rt->is_result && !is_bad(err_type(rt)) && !printable(err_type(rt))) {
            // A failing `main` shows its error.
            error(f->name_span, "`main` fails with " + a_type(err_type(rt)) + ", which can't be shown in a string" +
                                    lacking(err_type(rt), true));
        }
        prog_.main = f;
    }

    SharedCheck& S_;
    CheckContext ctx_;
    Types& T;
    Program& prog_;
    // What `derived` has worked out, for `Equal`, `Display`, `Hash` and `Order` (per-worker).
    struct Derived {
        std::unordered_map<const Type*, bool> known;
        std::vector<const Type*> order;
        std::vector<const Type*> active;
    };
    Derived derived_[kProps];
    std::unordered_map<std::pair<const Type*, int>, Item*, HandKeyHash> local_hand_;
    // D102: `std.core`'s names, its interfaces by property, and each type's hand-written functions.
    Scope*& core_scope_;
    Item* (&prop_iface_)[kProps];
    Type*& hasher_type_;
    bool& hand_ready_;  // every impl is known
    std::unordered_map<std::pair<const Type*, int>, Item*, HandKeyHash>& hand_;
    Name &n_Hasher_, &n_add_, &n_From_, &n_Error_, &n_Caller_, &n_context_, &n_Iterator_, &n_next_;
    Item*& from_iface_;
    Item*& iterator_iface_;  // `Iterator<T>`, which a `for` loop calls `next` on (CLX-101)
    Item*& index_iface_;     // `Index<K>`, which `a[k]` calls on a type of one's own (CLX-72)
    Item*& set_index_iface_; // `SetIndex<K, V>`, which `a[k] = v` calls
    Name &n_Index_, &n_SetIndex_, &n_index_, &n_set_index_;
    std::uint32_t held_iterators_ = 0;  // the loops that hold an iterator made for them
    // CLX-143: `Add`, `Sub`, `Mul`, `Div`, `Rem` and `Neg`, which the operators call on a struct,
    // an enum or a type parameter, and their functions' names, in the order of `kOperators`.
    static constexpr int kOperators = SharedCheck::kOperators;
    Name (&n_op_iface_)[kOperators];
    Name (&n_op_fn_)[kOperators];
    Item* (&op_iface_)[kOperators];
    // CLX-95: `std.core`'s `Error`, and the functions that make one from another error.
    Item*& error_item_;
    Item*& error_from_fn_;
    Item*& error_context_fn_;
    Item*& error_add_fn_;
    Expr* for_iter_ = nullptr;  // what the `for` loop being checked goes over
    Expr* indexed_ = nullptr;   // the `a[i]` whose index is being checked, for CLX-289's hint
    Expr* find_at_ = nullptr;   // what the `if let` or `let ... else` being checked matches, which can be `m.find(k)`
    // Only a resolved map lookup can explain why this comparison's `none` has no type.
    struct FindTest {
        Expr* call;
        Expr* none;
        Op op;
        bool reported = false;
    };
    FindTest* find_test_ = nullptr;
    const Expr* place_lhs_ = nullptr;  // the base of the field or index being checked
    int mut_loops_ = 0;                // `for ... in mut` loops and `match mut` arms around the code being checked
    std::unordered_set<std::uint64_t> mut_loop_errors_;  // where a place was used inside one, reported
    PartViews* part_views_ = nullptr;  // the names the pattern being checked binds as views (CLX-233)
    // A `let p = mut place else` in a block being checked, whose names must change something by its end.
    struct HeldViews {
        PartViews views;
        const Expr* place;
        bool ok;  // its pattern was checked without an error
    };
    std::vector<HeldViews> held_views_;
    Expr* let_value_ = nullptr;  // the value of the plain `let` being checked, the one place an arena list is made
    // D103: each generic interface with each list of arguments it's used with.
    std::unordered_map<std::pair<Item*, std::vector<Type*>>, Item*, ItemTypesHash>& iface_instances_;
    Name &n_JavaHashMap_, &n_JavaHashSet_, &n_OpenHashMap_, &n_OpenHashSet_, &n_LinkedMap_, &n_LinkedSet_, &n_JavaHash_, &n_java_hash_, &n_Send_;
    Name &n_Box_, &n_Shared_, &n_value_;
    Name &n_Deque_, &n_SlotMap_, &n_Handle_, &n_PriorityQueue_, &n_SortedMap_, &n_SortedSet_, &n_Arena_, &n_ArenaList_;
    Name &n_Sender_, &n_Receiver_, &n_Thread_, &n_Task_, &n_Pool_, &n_run_, &n_Library_;
    Name &n_self_, &n_underscore_, &n_Self_, &n_List_, &n_Map_, &n_Set_, &n_Copy_, &n_Equal_, &n_Display_, &n_Hash_, &n_Order_,
        &n_Ordering_, &n_copy_, &n_cmp_, &n_ok_, &n_err_, &n_closure_;
    Item*& result_item_;  // the enum behind `T ! E`, made when first needed
    Item*& ordering_item_;  // `Ordering`, made when first needed
    Expr* result_ok_ = nullptr;    // the one expression that may be a `T ! E` here: what `try`, `match` or `!` handles
    Expr* try_call_ = nullptr;     // the call a `try` holds, and what's expected of the `try`, which
    Type* try_expected_ = nullptr; // a generic call learns its types from (CLX-269)
    Expr* str_view_ok_ = nullptr;  // the argument that may be a `str` for a `String` it only looks at (CLX-141)
    std::vector<Name> &builtin_names_, &reserved_names_;
    std::unordered_set<Name>& builtin_name_set_;
    std::unordered_map<Name, Type*>& prim_by_name_;
    std::unordered_map<const Module*, std::unique_ptr<Scope>>& scopes_;
    std::unordered_map<Name, Qualified>& qualified_;
    std::unordered_map<Name, Qualified>* local_qualified_ = nullptr;
    std::unordered_map<Item*, std::pair<Name, Scope::Import*>>* qualify_by_item_ = nullptr;
    Scope* scope_ = nullptr;  // the module being worked on
    std::vector<Item*> &structs_, &enums_, &consts_, &impls_, &all_fns_, &externs_;
    std::vector<AttributeUse>& attribute_uses_;
    std::vector<FieldAttribute>& field_attributes_;
    std::unordered_map<const Item*, std::vector<std::string_view>>& attribute_reads_;
    std::unordered_map<std::string_view, Item*>& c_functions_;  // C functions by their C name
    std::unordered_map<std::string_view, Item*>& export_c_names_;  // `@export_c` functions by the name C calls (CLX-333)
    int unsafe_depth_ = 0;
    bool unsafe_used_ = false;  // the `unsafe` block being checked has done something unsafe
    int safe_only_suppress_ = 0;
    std::unordered_map<Item*, bool>& checking_consts_;
    Item* current_item_ = nullptr;
    Type* current_impl_type_ = nullptr;
    Item* fn_ = nullptr;
    std::size_t current_fn_idx_ = 0;
    std::uint32_t fn_closure_count_ = 0;
    std::vector<Item*> local_closures_emit_;
    std::vector<std::pair<Item*, bool>> local_closures_moves_;
    std::vector<Local*> visible_;
    std::vector<std::size_t> scope_marks_;
    std::vector<LoopCtx> loops_;
    std::vector<ParLoop> par_;  // the `parallel for` loops around the code being checked, outermost first
    // The places the `for` loops around the code go over, outermost first.
    std::vector<LoopBorrow> loop_borrows_;
    std::uint32_t next_loop_ = 1;
    std::uint32_t next_optional_call_ = 1;  // names `a?.m()`'s value, `?1`, `?2`, which code can't write
    Expr* optional_call_ = nullptr;         // the `a?.m()` whose call is being checked, innermost
    bool pattern_var_ = false;  // the names a pattern binds are `var`s
    std::vector<std::unique_ptr<DPat>> pool_;
    CheckPool worker_pool_;
    // Type aliases, `type Pt = (f64, f64)` (CLX-436).
    std::vector<Item*>& aliases_;
    // The expression `check` is given next, and the type as its declaration wrote it, which a
    // mismatch says as written when it names an alias (CLX-436).
    Expr* written_for_ = nullptr;
    const TypeExpr* written_ = nullptr;
    // Generics.
    std::vector<Item*>& interfaces_;
    std::vector<std::unique_ptr<ImplInfo>>& impl_infos_;
    std::unordered_map<const void*, std::vector<ImplInfo*>>& impls_by_head_;
    std::vector<std::pair<Type*, GenericParam*>>& param_decls_;
    std::unordered_map<Type*, Name>& param_names_;
    std::unordered_map<Type*, Span>& param_spans_;
    std::unordered_map<Type*, Item*>& param_owner_;
    std::unordered_map<Type*, std::uint8_t>& param_used_;
    std::vector<Given> env_;
    std::unordered_map<std::pair<Item*, std::vector<Type*>>, Type*, ItemTypesHash>& type_instances_;
    std::unordered_map<std::pair<Item*, std::vector<Type*>>, Item*, ItemTypesHash>& fn_instances_;
    std::vector<Type*>& instances_;
    std::unordered_map<const Item*, const ImplInfo*> drop_impls_;  // by generic `@handle` struct, the `impl` its `drop` is in
    std::size_t drops_made_ = 0;  // how many of `instances_` `make_drops` has been through
    std::unordered_map<Item*, std::vector<Type*>>& unfilled_;
    std::vector<Item*>& pending_fns_;
    std::vector<DeferredBounds>& deferred_bounds_;
    std::vector<std::tuple<const Type*, Span, TableKind>>& deferred_keys_;
    std::unordered_set<std::string>& c_names_;
    std::unordered_set<std::string>& prefixes_;
    std::unordered_set<Item*>& failed_generics_;
    // The generic types whose instances were reported as never ending.
    std::unordered_set<const Item*>& deep_reported_;
    // Instances currently active in `fill_unfilled`, `fill_instance` or `check_instance_defaults`.
    std::vector<Type*> filling_;
    std::vector<Item*>& closure_items_;  // the closures that are emitted, in the order they were checked (CLX-98)
    // Every closure, for the ownership pass, and whether its errors are reported: an instance's
    // were its definition's.
    std::vector<std::pair<Item*, bool>>& closure_moves_;
    bool callable_ok_ = false;          // resolving a bound, where `Fn(A) -> R` can be written
    std::vector<Type*>& pending_defaults_;  // instances made before the generic structs' defaults were checked
    bool& defaults_ready_;
    bool& defer_bounds_;
    bool instance_mode_ = false;
    bool dyn_self_ = false;  // the next `fn_call` is through a `dyn`, from `dyn_call`
    std::unordered_map<std::tuple<Type*, Item*, Item*>, Type*, ProjKeyHash>& projections_;  // `C.Item`, by `C`, interface and member
};

}  // namespace

void check_program(CheckContext ctx, const std::vector<Module*>& modules, Program& program, const CheckOptions& options,
                   IncrementalCheck* incr) {
    SharedCheck shared(ctx, program);
    Checker c(shared, ctx, true);
    c.run(modules, options, incr);
}

LinkedLibraries linked_libraries(const Program& program, std::string_view os) {
    LinkedLibraries out;
    for (const Program::Link& l : program.links) {
        if (!l.os.empty() && l.os != os) continue;
        // Frameworks are Apple's, so they're linked only for macOS and iOS.
        if (l.framework && os != "macos" && os != "ios") continue;
        bool called = l.item->used;
        for (const Item* m : l.item->members) called = called || m->used;
        if (!called) continue;
        std::vector<std::string>& to = l.framework ? out.frameworks : out.libraries;
        std::string name(l.name);
        if (std::find(to.begin(), to.end(), name) == to.end()) to.push_back(name);
    }
    return out;
}

}  // namespace calx
