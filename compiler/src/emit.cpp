#include "emit.h"

#include <algorithm>
#include <atomic>
#include <cctype>
#include <chrono>
#include <cmath>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <filesystem>
#include <functional>
#include <map>
#include <memory>
#include <mutex>
#include <optional>
#include <span>
#include <string>
#include <thread>
#include <unordered_map>
#include <unordered_set>

#include "contracts.h"
#include "incr.h"
#include "jobs.h"

namespace calx {

namespace {

const std::unordered_set<std::string_view>& c_reserved() {
    static const std::unordered_set<std::string_view> words = {
        "auto", "break", "case", "char", "const", "continue", "default", "do", "double", "else", "enum", "extern",
        "float", "for", "goto", "if", "inline", "int", "long", "register", "restrict", "return", "short", "signed",
        "sizeof", "static", "struct", "switch", "typedef", "union", "unsigned", "void", "volatile", "while",
        "_Bool", "_Complex", "_Imaginary", "_Alignas", "_Alignof", "_Atomic", "_Generic", "_Noreturn",
        "_Static_assert", "_Thread_local", "asm", "typeof", "main",
        // What clang and gcc predefine as `1` in GNU C, on Linux and on 32-bit x86.
        "unix", "linux", "i386",
    };
    return words;
}

// Text put together from its first part to its last: `InOrder() << "(" << expr(a) << " + " << expr(b) << ")"`.
//
// C++ doesn't say which side of a `+`, or which argument of a call, is worked out first. Clang takes the
// last one first when it builds for Windows' MSVC target, as calx.exe is, and g++ does everywhere. The
// left side of a `<<` always comes first. So where two parts each write code, they're joined with this:
// what the first one holds, such as a string a call made, has to be known when the second one is
// written, since a `try` in it drops all that's held on its way out (CLX-905).
class InOrder {
public:
    template <typename T>
    InOrder&& operator<<(const T& part) && {
        text_ += part;
        return std::move(*this);
    }
    operator std::string() && { return std::move(text_); }

private:
    std::string text_;
};

// A path for `#line`, whose string clang takes no numbered escapes in: a letter that isn't ASCII is
// written as it is.
static std::string line_path(std::string_view s) {
    std::string out = "\"";
    for (char c : s) {
        if (c == '"' || c == '\\' || c == '?') out += '\\';
        out += static_cast<unsigned char>(c) < 0x20 ? '_' : c;
    }
    return out + "\"";
}

std::string c_string_literal(std::string_view s) {
    std::string out;
    out.reserve(s.size() + 2);
    out += '"';
    // Runs of bytes that need no escape go in whole: a table of text, such as std.unicode.names',
    // is hundreds of KB of them.
    std::size_t i = 0, n = s.size();
    while (i < n) {
        std::size_t j = i;
        while (j < n) {
            unsigned char c = static_cast<unsigned char>(s[j]);
            if (c < 0x20 || c >= 0x7F || c == '"' || c == '\\' || c == '?') break;
            j++;
        }
        out.append(s.data() + i, j - i);
        if (j == n) break;
        unsigned char c = static_cast<unsigned char>(s[j]);
        if (c == '"' || c == '\\') {
            out += '\\';
            out += static_cast<char>(c);
        } else if (c == '?') {
            out += "\\?";  // never a trigraph
        } else {
            char buf[4] = {'\\', static_cast<char>('0' + (c >> 6)), static_cast<char>('0' + ((c >> 3) & 7)),
                           static_cast<char>('0' + (c & 7))};
            out.append(buf, 4);
        }
        i = j + 1;
    }
    out += '"';
    return out;
}

class Emitter {
public:
    enum GlueKind : int { gk_drop = 0, gk_copy = 1, gk_eq = 2, gk_show = 3, gk_hash = 4, gk_cmp = 5, gk_table = 6, gk_count = 7 };

    Emitter(const Program& prog, const Sources& sources, const Names& names, const EmitOptions& opt)
        : Emitter(prog, sources, names, opt, std::make_unique<SharedEmit>()) {}

    static bool gives_views(const Expr* e) { return views_parts(e); }  // for analyze.cpp

    // Each module becomes one C file (or deterministic hash-bucketed shards when large), with
    // shared generic instances emitted once in shared units and exact per-file glue, so every
    // file's text says everything it depends on and its hash is a complete cache key (D64, D75).
    static std::uint64_t fnv1a(std::string_view s) {
        std::uint64_t h = 14695981039346656037ull;
        for (unsigned char c : s) h = (h ^ c) * 1099511628211ull;
        return h;
    }

    // Stable power-of-2 shard count from emitted body bytes so small edits don't reshuffle buckets.
    std::size_t shard_count(std::size_t fn_count, std::size_t body_bytes, bool small_prog = false) const {
        if (opt_.tests && fn_count >= 64) return 4;
        std::size_t min_bytes = small_prog ? (192u << 10) : (512u << 10);
        if (fn_count < 16 || body_bytes <= min_bytes) return 1;
        if (body_bytes <= (2u << 20)) return 4;
        if (body_bytes <= (6u << 20)) return 8;
        if (body_bytes <= (12u << 20)) return 16;
        return 32;
    }

    static std::size_t shard_by_name(const Item* f, std::size_t k) { return static_cast<std::size_t>(fnv1a(f->c_name) % k); }

    // Which of a large module's `k` files each of its functions goes in. Clang puts far less inline
    // from another file than from the same one, even with thin LTO, so a release build keeps
    // functions beside the ones they call: they're put in the order a walk of the calls meets them,
    // and that's cut into `k` parts of about the same size, where a new walk starts if one does
    // nearby. A debug build puts nothing inline, so it goes by the name, which moves no function
    // when another is added.
    std::vector<std::size_t> shards_of(const std::vector<Item*>& own, std::size_t k) const {
        std::vector<std::size_t> shard(own.size());
        if (!opt_.release) {
            for (std::size_t i = 0; i < own.size(); i++) shard[i] = shard_by_name(own[i], k);
            return shard;
        }
        std::unordered_map<const Item*, std::size_t> at;
        std::size_t left = 0;
        for (std::size_t i = 0; i < own.size(); i++) {
            const FnOut& o = fns_.at(own[i]);
            at[own[i]] = i;
            left += o.body.size() + o.helpers.size();
        }
        std::vector<char> called(own.size(), 0), seen(own.size(), 0);
        for (Item* f : own) {
            for (Item* g : fns_.at(f).uses.fns) {
                if (auto it = at.find(g); g != f && it != at.end()) called[it->second] = 1;
            }
        }
        std::size_t s = 0, size = 0, most = left / k;
        std::vector<std::size_t> stack;
        auto walk = [&](std::size_t from) {
            if (seen[from]) return;
            bool start = true;
            stack.push_back(from);
            while (!stack.empty()) {
                std::size_t i = stack.back();
                stack.pop_back();
                if (seen[i]) continue;
                seen[i] = 1;
                if (s + 1 < k && size >= (start ? most - most / 4 : most + most / 4)) {
                    s++;
                    size = 0;
                    most = left / (k - s);
                }
                start = false;
                const FnOut& o = fns_.at(own[i]);
                shard[i] = s;
                size += o.body.size() + o.helpers.size();
                left -= o.body.size() + o.helpers.size();
                for (std::size_t j = o.uses.fns.size(); j-- > 0;) {
                    if (auto it = at.find(o.uses.fns[j]); it != at.end() && !seen[it->second]) stack.push_back(it->second);
                }
            }
        };
        for (std::size_t i = 0; i < own.size(); i++) {
            if (!called[i]) walk(i);
        }
        for (std::size_t i = 0; i < own.size(); i++) walk(i);
        return shard;
    }

    // Whether outlining this glue function into a shared unit pays off (keeps tiny 1-line
    // primitive List/Optional drop/copy inline everywhere).
    static bool is_shareable_glue(const Type* t, int gk) {
        if (gk == gk_table) return is_table(t) && t->table != TableKind::sorted;
        if (gk == gk_drop || gk == gk_copy) {
            if (is_copy(t)) return false;
            if ((t->kind == TypeKind::list && !t->shared && !t->arena_list) || t->kind == TypeKind::optional) {
                if (is_copy(t->elem)) return false;
            }
            return true;
        }
        if (gk == gk_eq && t->kind == TypeKind::optional) return false;
        return true;
    }

    std::string glue_name(const Type* t, int gk) const {
        switch (gk) {
            case gk_drop: return "cx_drop_" + part(t);
            case gk_copy: return "cx_copy_" + part(t);
            case gk_eq: return "cx_eq_" + part(t);
            case gk_show: return "cx_show_" + part(t);
            case gk_hash: return "cx_hash_" + part(t);
            case gk_cmp: return "cx_cmp_" + part(t);
            case gk_table: return "cx_table_" + part(t);
            default: return {};
        }
    }

    // A struct with this many fields is one that edits often change, and that much of the program
    // names.
    static constexpr std::size_t kBigStruct = 64;

    // The struct with the most fields that a type's layout depends on, among the big ones, or null.
    const Type* big_struct(const Type* t) {
        if (!t || !is_named_type(t)) return nullptr;
        if (auto it = big_structs_.find(t); it != big_structs_.end()) return it->second;
        const Type* big = nullptr;
        auto add = [&](const Type* x) { big = bigger(big, big_struct(x)); };
        switch (t->kind) {
            case TypeKind::struct_:
                if (t->item->fields.size() >= kBigStruct) big = t;
                for (const FieldDecl& f : t->item->fields) add(f.resolved);
                break;
            case TypeKind::enum_:
                for (const VariantDecl& v : t->item->variants) for (const Type* x : v.types) add(x);
                break;
            case TypeKind::array:
            case TypeKind::optional: add(t->elem); break;
            case TypeKind::tuple:
                for (const Type* e : t->elems) add(e);
                break;
            default: break;
        }
        big_structs_[t] = big;
        return big;
    }

    static const Type* bigger(const Type* a, const Type* b) {
        if (!a || !b) return a ? a : b;
        std::size_t x = a->item->fields.size(), y = b->item->fields.size();
        if (x != y) return x > y ? a : b;
        return a->item->c_name <= b->item->c_name ? a : b;
    }

    // The biggest struct whose layout the functions' C needs, their closures' included, as the name
    // to keep them in a unit with others by, or "". So when such a struct changes, few units that
    // don't use it are compiled again (CLX-816).
    std::string_view layout_key(const std::vector<Item*>& fns) {
        const Type* big = nullptr;
        // A list's or a table's own functions use what it holds, too, and a `dyn`'s table what its
        // methods take and give. A function's type only names those.
        auto add = [&](const Type* t) {
            big = bigger(big, big_struct(t));
            if (t->kind == TypeKind::fn_) return;
            for (const Type* e : {t->elem, t->key, t->entry}) big = bigger(big, big_struct(e));
            if (t->kind != TypeKind::dyn) return;
            for (const Type* f : t->elems) {
                big = bigger(big, big_struct(f->elem));
                for (const Type* e : f->elems) big = bigger(big, big_struct(e));
            }
        };
        std::vector<const Item*> work(fns.begin(), fns.end());
        std::unordered_set<const Item*> seen(fns.begin(), fns.end());
        for (std::size_t i = 0; i < work.size(); i++) {
            auto it = fns_.find(work[i]);
            if (it == fns_.end()) continue;
            for (const Uses* u : {&it->second.sig_uses, &it->second.uses}) {
                for (const auto* list : {&u->types, &u->tables, &u->heaps, &u->slot_maps, &u->sorts, &u->copies, &u->eqs,
                                         &u->shows, &u->hashes, &u->cmps}) {
                    for (const Type* t : *list) add(t);
                }
                for (const DynTable* d : u->dyns) {
                    add(d->dyn);
                    add(d->t);
                }
                for (const Item* g : u->fns) {
                    if (g->is_closure && seen.insert(g).second) work.push_back(g);
                }
            }
        }
        return big ? big->item->c_name : std::string_view();
    }

    // Something to put in a unit: what to keep it with others by, the first the most, and how much
    // C it is.
    struct Placing {
        std::vector<std::string_view> keys;
        std::size_t bytes = 0;
    };

    // Gives each its unit, and returns how many there are. Those with the same first key go
    // together, by the next key when that's too much for one unit, and by the last key's hash in
    // the end. Keys with little share units, by hash. So what's in a unit depends on its own
    // functions, and moves only when a group doubles or halves.
    static std::size_t place(const std::vector<Placing>& all, std::size_t unit_bytes, std::vector<std::size_t>& at) {
        at.assign(all.size(), 0);
        std::size_t units = 0;
        auto size = [&](const std::vector<std::size_t>& some) {
            std::size_t n = 0;
            for (std::size_t i : some) n += all[i].bytes;
            return n;
        };
        auto spread = [&](const std::vector<std::size_t>& some, std::size_t level) {
            std::size_t n = size(some), k = 1;
            while (k * unit_bytes < n) k *= 2;
            for (std::size_t i : some) at[i] = units + static_cast<std::size_t>(fnv1a(all[i].keys[level]) % k);
            units += k;
        };
        std::function<void(const std::vector<std::size_t>&, std::size_t)> split = [&](const std::vector<std::size_t>& some, std::size_t level) {
            if (level + 1 == all[some[0]].keys.size() || size(some) <= unit_bytes) return spread(some, level);
            std::map<std::string_view, std::vector<std::size_t>> by;
            for (std::size_t i : some) by[all[i].keys[level]].push_back(i);
            std::vector<std::size_t> rest;
            for (const auto& [key, group] : by) {
                if (size(group) >= unit_bytes / 2) split(group, level + 1);
                else rest.insert(rest.end(), group.begin(), group.end());
            }
            if (!rest.empty()) spread(rest, level);
        };
        std::vector<std::size_t> every(all.size());
        for (std::size_t i = 0; i < every.size(); i++) every[i] = i;
        if (!every.empty()) split(every, 0);
        return units;
    }

    std::vector<CFile> run(IncrementalEmit* incr = nullptr) {
        bool detail = std::getenv("CALX_TIMINGS_DETAIL") != nullptr;
        auto now = [] { return std::chrono::steady_clock::now(); };
        auto since = [](auto t) { return std::chrono::duration<double, std::milli>(std::chrono::steady_clock::now() - t).count(); };
        auto t0 = now();
        bool inc = incr && incr->incremental;
        // Precompute source absolute paths and compound type names in deterministic `prog_.type_order`
        // order so worker threads read them lock-free during parallel `emit_fn` and plan assembly.
        for (std::uint32_t id = 1; id <= sources_.count(); id++) (void)abs_path(id);
        for (const Type* t : prog_.type_order) {
            switch (t->kind) {
                case TypeKind::array: case TypeKind::optional: case TypeKind::tuple: case TypeKind::list:
                case TypeKind::deque: case TypeKind::map: case TypeKind::set: case TypeKind::fn_:
                case TypeKind::slot_map: case TypeKind::dyn:
                    (void)compound_name(t);
                    break;
                default: break;
            }
        }
        std::vector<Item*> to_emit;
        to_emit.reserve(prog_.fns.size());
        for (Item* f : prog_.fns) {
            if (inc) {
                if (f->body_skipped) continue;
                if (!f->origin && !f->is_closure && !f->module->builtin && !incr->dirty_modules.count(f->module)) continue;
                if ((f->origin || f->module->builtin) && !f->is_closure &&
                    incr->cached_shared_gens.count(std::string(f->c_name))) {
                    continue;
                }
            }
            to_emit.push_back(f);
        }
        std::size_t n_fns = to_emit.size();
        fns_.reserve(n_fns);
        unsigned max_threads = job_count();
        unsigned fn_threads = n_fns >= 64 ? std::min<unsigned>(static_cast<unsigned>(n_fns / 16), max_threads) : 1;
        if (fn_threads <= 1) {
            for (Item* f : to_emit) fns_.emplace(f, emit_fn(f));
        } else {
            std::vector<FnOut> results(n_fns);
            parallel_ = true;
            std::atomic<std::size_t> next{0};
            std::vector<std::thread> workers;
            workers.reserve(fn_threads);
            for (unsigned t = 0; t < fn_threads; t++) {
                workers.emplace_back([&] {
                    Emitter w(prog_, sources_, names_, opt_, *shared_);
                    for (;;) {
                        std::size_t start = next.fetch_add(16, std::memory_order_relaxed);
                        if (start >= n_fns) break;
                        std::size_t end = std::min(start + 16, n_fns);
                        for (std::size_t i = start; i < end; i++) {
                            results[i] = w.emit_fn(to_emit[i]);
                        }
                    }
                });
            }
            for (auto& w : workers) w.join();
            parallel_ = false;
            for (std::size_t i = 0; i < n_fns; i++) fns_.emplace(to_emit[i], std::move(results[i]));
        }
        double fn_ms = since(t0);
        auto t1 = now();
        for (Item* c : prog_.consts) consts_.emplace(c, emit_const(c));
        double const_ms = since(t1);
        auto t2 = now();

        // Unused standard library functions can pull in runtime parts even when the linker
        // discards those functions. For example, std.process.exit needs no process launchers.
        // A partial build can't see calls in cached files, so it keeps whole dirty modules.
        // std.build hashes the emitted C. Keep the same set of definitions in both modes.
        const bool trim_std = opt_.release && !opt_.wasm32 && !opt_.tests && !opt_.library &&
                              !opt_.staticlib && !opt_.plugin && !build_id_;
        auto from_std = [&](const Item* f) {
            return !f->module->name.parts.empty() && text(f->module->name.parts[0]) == "std";
        };
        const bool trace_calls = opt_.wasm32 || (trim_std && !inc && prog_.main);
        std::unordered_set<const Item*> reachable;
        if (trace_calls) {
            std::vector<Item*> work;
            std::unordered_set<const Type*> seen_types;
            auto mark_fn = [&](Item* g) {
                if (!g || g->is_extern) return;
                if (fns_.count(g) && reachable.insert(g).second) work.push_back(g);
            };
            auto mark_type = [&](auto& self, const Type* t) -> void {
                if (!t || !seen_types.insert(t).second) return;
                for (int prop = 0; prop < kProps; prop++) {
                    if (Item* h = hand(t, prop)) mark_fn(h);
                }
                if (t->kind == TypeKind::struct_ && t->item && t->item->drop_fn) mark_fn(t->item->drop_fn);
                for (const Type* x : held(t)) self(self, x);
                if (t->kind == TypeKind::optional && t->elem) self(self, t->elem);
                if (t->kind == TypeKind::pointer && t->elem) self(self, t->elem);
            };
            std::unordered_set<const Item*> seen_consts;
            auto mark_const = [&](auto& self, const Item* c) -> void {
                if (!c || !seen_consts.insert(c).second) return;
                auto ci = consts_.find(c);
                if (ci == consts_.end()) return;
                for (Item* g : ci->second.uses.fns) mark_fn(g);
                for (const Type* t : ci->second.uses.types) mark_type(mark_type, t);
                for (const DynTable* d : ci->second.uses.dyns) {
                    for (Item* g : d->fns) mark_fn(g);
                }
                for (const Item* nc : ci->second.uses.consts) self(self, nc);
            };
            if (prog_.main) mark_fn(prog_.main);
            for (Item* f : prog_.c_exports) mark_fn(f);
            // WebAssembly starts at the entry points alone. Native builds also keep all
            // written application functions, including their references into std.
            if (trim_std) {
                for (Item* f : to_emit) {
                    if (!f->origin && !f->is_closure && !f->module->builtin && !from_std(f)) mark_fn(f);
                }
            }
            for (std::size_t wi = 0; wi < work.size(); wi++) {
                const Uses& u = fns_.at(work[wi]).uses;
                for (Item* g : u.fns) mark_fn(g);
                for (const Type* t : u.types) mark_type(mark_type, t);
                for (const DynTable* d : u.dyns) {
                    for (Item* g : d->fns) mark_fn(g);
                }
                for (const Item* c : u.consts) mark_const(mark_const, c);
            }
        }
        std::unordered_map<Module*, std::vector<Item*>> mod_fns;
        for (Item* f : to_emit) {
            if (trace_calls && !reachable.count(f)) continue;
            if (!f->origin && !f->is_closure && !f->module->builtin) mod_fns[f->module].push_back(f);
        }

        // Assign each own function to its unit index (sharding large modules deterministically).
        struct UnitSpec {
            Module* module = nullptr;
            std::string file_name;
            std::string owner_tag;
            bool has_main = false;
            bool has_exports = false;
            bool has_wasm_hooks = false;
            bool sharded = false;
            bool is_main_mod = false;
            std::vector<Item*> own;
            std::vector<const Type*> own_glue[gk_count];
        };
        std::vector<UnitSpec> units;
        std::unordered_map<const Item*, std::size_t> owner_unit;
        constexpr std::size_t kExternalCached = SIZE_MAX;
        Module* main_module = prog_.modules.empty() ? nullptr : prog_.modules.back();
        struct SmallMod {
            Module* m;
            const std::vector<Item*>* own;
            std::size_t body_bytes;
            bool has_attrs;
        };
        std::vector<SmallMod> small_mods;
        std::size_t small_total_bytes = 0;
        std::unordered_map<std::string, std::size_t> inc_grp_uid;
        for (Module* m : prog_.modules) {
            if (m->builtin) continue;
            if (inc && !incr->dirty_modules.count(m)) continue;
            bool is_main = m == main_module;
            bool has_main = is_main && (prog_.main || opt_.tests);
            bool has_exports = is_main && opt_.library && !prog_.exports.empty();
            bool has_wasm_hooks = is_main && opt_.wasm32 &&
                                  (prog_.wasm_panic_import || prog_.wasm_write_import || prog_.wasm_random_import);
            auto it = mod_fns.find(m);
            const std::vector<Item*>* own = it != mod_fns.end() ? &it->second : nullptr;
            if ((!own || own->empty()) && !has_main && !has_exports && !has_wasm_hooks) continue;
            std::size_t k = 1;
            std::size_t body_bytes = 0;
            const std::unordered_set<std::size_t>* only_shards = nullptr;
            bool has_dirty_shards = false;
            if (inc) {
                auto ds_it = incr->dirty_shards.find(m);
                if (ds_it != incr->dirty_shards.end()) {
                    k = ds_it->second.first;
                    only_shards = &ds_it->second.second;
                    has_dirty_shards = true;
                }
            }
            if (!has_dirty_shards && own) {
                for (Item* f : *own) {
                    const FnOut& o = fns_.at(f);
                    body_bytes += o.body.size() + o.helpers.size();
                }
                k = shard_count(own->size(), body_bytes, prog_.modules.size() < 48);
            }
            if (incr) incr->out_mod_shards[std::string(m->prefix)] = k;
            if (k == 1) {
                if (inc) {
                    auto mg = incr->mod_groups.find(m);
                    if (mg != incr->mod_groups.end() && !has_main && !has_exports) {
                        const std::string& gfile = mg->second;
                        auto gi = inc_grp_uid.find(gfile);
                        std::size_t uid = 0;
                        if (gi == inc_grp_uid.end()) {
                            uid = units.size();
                            UnitSpec u;
                            u.file_name = gfile;
                            std::string stem = gfile.size() > 2 ? gfile.substr(0, gfile.size() - 2) : gfile;
                            if (stem.compare(0, 5, "__cx_") == 0) stem = "__" + stem.substr(5);
                            u.owner_tag = stem;
                            units.push_back(std::move(u));
                            inc_grp_uid[gfile] = uid;
                        } else {
                            uid = gi->second;
                        }
                        if (own) {
                            for (Item* f : *own) {
                                units[uid].own.push_back(f);
                                owner_unit[f] = uid;
                            }
                        }
                        incr->out_group_members[units[uid].owner_tag].push_back(std::string(m->prefix));
                        continue;
                    }
                } else if (!has_main && !has_exports && !has_wasm_hooks && own && body_bytes < (256u << 10)) {
                    small_mods.push_back({m, own, body_bytes, module_has_library_attrs(m, names_)});
                    small_total_bytes += body_bytes;
                    continue;
                }
                std::size_t idx = units.size();
                UnitSpec u;
                u.module = m;
                u.file_name = std::string(m->prefix) + ".c";
                u.owner_tag = std::string(m->prefix);
                u.has_main = has_main;
                u.has_exports = has_exports;
                u.has_wasm_hooks = has_wasm_hooks;
                u.is_main_mod = is_main;
                if (own) {
                    u.own = *own;
                    for (Item* f : u.own) owner_unit[f] = idx;
                }
                units.push_back(std::move(u));
            } else {
                std::vector<std::size_t> shard_uid(k, SIZE_MAX);
                for (std::size_t s = 0; s < k; s++) {
                    if (only_shards && !only_shards->count(s)) continue;
                    shard_uid[s] = units.size();
                    UnitSpec u;
                    u.module = m;
                    u.file_name = std::string(m->prefix) + "__s" + std::to_string(s) + ".c";
                    u.owner_tag = std::string(m->prefix);
                    u.has_main = has_main && s == 0;
                    u.has_exports = has_exports && s == 0;
                    u.has_wasm_hooks = has_wasm_hooks && s == 0;
                    u.sharded = true;
                    u.is_main_mod = is_main;
                    units.push_back(std::move(u));
                }
                if (own) {
                    std::vector<std::size_t> shard;
                    if (!has_dirty_shards) shard = shards_of(*own, k);
                    for (std::size_t i = 0; i < own->size(); i++) {
                        Item* f = (*own)[i];
                        std::size_t s = 0;
                        if (!has_dirty_shards) {
                            s = shard[i];
                        } else if (!opt_.release) {
                            s = shard_by_name(f, k);
                        } else if (auto was = incr->fn_shards.find(std::string(f->c_name)); was != incr->fn_shards.end()) {
                            s = was->second;
                        } else {
                            // Its file isn't known, so the whole program is emitted.
                            incr->out_needs_full = std::string(f->c_name);
                            return {};
                        }
                        if (incr) incr->out_fn_shards[std::string(f->c_name)] = s;
                        if (shard_uid[s] == SIZE_MAX) continue;
                        units[shard_uid[s]].own.push_back(f);
                        owner_unit[f] = shard_uid[s];
                    }
                }
            }
        }
        // Group small unsharded modules deterministically on large projects (> 48 modules) to
        // eliminate hundreds of redundant clang spawns and repeated typedef/struct headers without
        // hurting parallelism on small/medium scripts.
        if (!small_mods.empty()) {
            if (small_mods.size() >= 48) {
                // About as many as this, with those that need the same big struct's layout together.
                std::size_t by_bytes = (small_total_bytes + (256u << 10) - 1) / (256u << 10);
                std::size_t wanted = std::min<std::size_t>(small_mods.size() / 3, std::max<std::size_t>(24, std::min<std::size_t>(48, by_bytes)));
                std::size_t unit_bytes = 256;
                while (unit_bytes * wanted < small_total_bytes) unit_bytes *= 2;
                // A tiny module counts as half an average one, so no file gets most of them: an edit
                // to one checks and emits the rest of its file again.
                std::size_t least = small_total_bytes / small_mods.size() / 2 + 1;
                // Only a full build emits a module with a library's attributes again, since that runs
                // them. An edit emits its module's whole group again, so those have groups of their own.
                std::vector<std::size_t> at(small_mods.size());
                std::size_t g_count = 0;
                for (bool attrs : {true, false}) {
                    std::vector<Placing> all;
                    std::vector<std::size_t> which, in;
                    for (std::size_t i = 0; i < small_mods.size(); i++) {
                        const SmallMod& sm = small_mods[i];
                        if (sm.has_attrs != attrs) continue;
                        all.push_back({{layout_key(*sm.own), sm.m->prefix}, std::max(sm.body_bytes, least)});
                        which.push_back(i);
                    }
                    std::size_t k = place(all, unit_bytes, in);
                    for (std::size_t j = 0; j < which.size(); j++) at[which[j]] = g_count + in[j];
                    g_count += k;
                }
                std::size_t base = units.size();
                for (std::size_t g = 0; g < g_count; g++) {
                    UnitSpec u;
                    u.file_name = "__cx_grp_" + std::to_string(g) + ".c";
                    u.owner_tag = "__grp_" + std::to_string(g);
                    units.push_back(std::move(u));
                }
                for (std::size_t i = 0; i < small_mods.size(); i++) {
                    const SmallMod& sm = small_mods[i];
                    std::size_t uid = base + at[i];
                    for (Item* f : *sm.own) {
                        units[uid].own.push_back(f);
                        owner_unit[f] = uid;
                    }
                    if (incr) incr->out_group_members[units[uid].owner_tag].push_back(std::string(sm.m->prefix));
                }
            } else {
                for (const SmallMod& sm : small_mods) {
                    std::size_t idx = units.size();
                    UnitSpec u;
                    u.module = sm.m;
                    u.file_name = std::string(sm.m->prefix) + ".c";
                    u.owner_tag = std::string(sm.m->prefix);
                    u.own = *sm.own;
                    for (Item* f : u.own) owner_unit[f] = idx;
                    units.push_back(std::move(u));
                }
            }
        }

        // Pre-register cached shared generic instances as externally defined so dirty units
        // emit `extern` prototypes instead of duplicate definitions.
        if (inc && !incr->cached_shared_gens.empty()) {
            for (Item* f : prog_.fns) {
                if ((f->origin || f->module->builtin) && !f->is_closure &&
                    incr->cached_shared_gens.count(std::string(f->c_name))) {
                    owner_unit[f] = kExternalCached;
                }
            }
        }

        // Count how many units reach each generic instance or builtin (`std.core`) function.
        // Instances reached by 2+ units are emitted once in shared units instead of duplicated
        // into every caller `.c` file.
        std::unordered_map<const Item*, std::size_t> gen_uses;
        std::vector<Item*> gen_order;
        std::unordered_set<const Item*> gen_seen;
        auto is_shareable = [&](const Item* g) {
            if (g->is_extern || g->is_closure) return false;
            if (!g->origin && !g->module->builtin) return false;
            if (inc && owner_unit.count(g)) return false;  // already in cached __cx_gen*.o
            return true;
        };
        for (const UnitSpec& u : units) {
            std::unordered_set<const Item*> visited;
            std::vector<Item*> stack = u.own;
            if (u.has_exports) {
                for (const Program::Export& x : prog_.exports) stack.push_back(x.fn);
            }
            if (u.has_main) {
                if (opt_.tests) {
                    for (Item* t : prog_.tests) stack.push_back(t);
                } else if (prog_.main) {
                    stack.push_back(prog_.main);
                }
            }
            for (Item* f : stack) visited.insert(f);
            for (std::size_t i = 0; i < stack.size(); i++) {
                Item* cur = stack[i];
                auto fn_it = fns_.find(cur);
                if (fn_it == fns_.end()) continue;
                for (Item* g : fn_it->second.uses.fns) {
                    if (g->is_extern) continue;
                    if (is_shareable(g)) {
                        if (visited.insert(g).second) {
                            gen_uses[g]++;
                            if (gen_seen.insert(g).second) gen_order.push_back(g);
                            stack.push_back(g);
                        }
                    } else if (g->is_closure) {
                        if (visited.insert(g).second) stack.push_back(g);
                    }
                }
            }
        }

        std::size_t total_gen_bytes = 0;
        for (Item* g : gen_order) {
            if (g->origin) {
                auto it = fns_.find(g);
                if (it != fns_.end()) total_gen_bytes += it->second.body.size() + it->second.helpers.size();
            }
        }
        bool split_all_gens = !inc && total_gen_bytes > (256u << 10);
        std::vector<Item*> shared_gens;
        std::size_t shared_bytes = 0;
        for (Item* g : gen_order) {
            auto it = fns_.find(g);
            if (it == fns_.end()) continue;
            std::size_t sz = it->second.body.size() + it->second.helpers.size();
            if (gen_uses[g] >= 2 || (split_all_gens && g->origin && sz > 256)) {
                shared_gens.push_back(g);
                shared_bytes += sz;
            }
        }
        if (!shared_gens.empty()) {
            auto add_units = [&](const std::string& stem, std::size_t k) {
                std::size_t first = units.size();
                for (std::size_t s = 0; s < k; s++) {
                    UnitSpec u;
                    u.file_name = stem + (k == 1 ? "" : "__s" + std::to_string(s)) + ".c";
                    u.owner_tag = inc ? "__inc_gen__" : "__gen__";
                    units.push_back(std::move(u));
                }
                return first;
            };
            auto put = [&](Item* g, std::size_t at) {
                units[at].own.push_back(g);
                owner_unit[g] = at;
            };
            if (inc || shared_bytes <= (4u << 20)) {
                std::size_t gk = inc || shared_bytes <= (512u << 10) ? 1 : shared_bytes <= (2u << 20) ? 4 : 8;
                std::size_t first = add_units(inc ? "__cx_inc_gen" : "__cx_gen", gk);
                for (Item* g : shared_gens) put(g, first + fnv1a(g->c_name) % gk);
            } else {
                // In a large program, instances that need the same big struct's layout go together,
                // then those written in the same module, so an edit recompiles a few units and not
                // every one (CLX-816).
                std::size_t unit_bytes = 512u << 10;
                while (unit_bytes < (4u << 20) && unit_bytes * 16 < shared_bytes) unit_bytes *= 2;
                std::vector<Placing> all;
                for (Item* g : shared_gens) {
                    const FnOut& o = fns_.at(g);
                    all.push_back({{layout_key({g}), g->module->prefix, g->c_name}, o.body.size() + o.helpers.size()});
                }
                std::vector<std::size_t> at;
                std::size_t first = add_units("__cx_gen", place(all, unit_bytes, at));
                for (std::size_t i = 0; i < shared_gens.size(); i++) put(shared_gens[i], first + at[i]);
            }
        }

        // Identify nontrivial glue functions (`drop`, `copy`, `eq`, `show`, `hash`, `cmp`) used
        // across 2+ code units, plus their transitive nontrivial glue children, and emit each once
        // in deterministic shared glue units so caller files only emit a 1-line `extern` prototype.
        std::unordered_map<const Type*, std::size_t> glue_uses[gk_count];
        for (const UnitSpec& u : units) {
            std::unordered_set<const Type*> seen_g[gk_count];
            auto note_g = [&](int gk, const Type* t) {
                if (is_shareable_glue(t, gk) && seen_g[gk].insert(t).second) glue_uses[gk][t]++;
            };
            std::unordered_set<const Item*> visited;
            std::vector<Item*> stack = u.own;
            for (Item* f : stack) visited.insert(f);
            for (std::size_t i = 0; i < stack.size(); i++) {
                auto fn_it = fns_.find(stack[i]);
                if (fn_it == fns_.end()) continue;
                const Uses& us = fn_it->second.uses;
                for (const Type* t : us.drops) note_g(gk_drop, t);
                for (const Type* t : us.copies) note_g(gk_copy, t);
                for (const Type* t : us.eqs) note_g(gk_eq, t);
                for (const Type* t : us.shows) note_g(gk_show, t);
                for (const Type* t : us.hashes) note_g(gk_hash, t);
                for (const Type* t : us.cmps) note_g(gk_cmp, t);
                for (const DynTable* d : us.dyns) {
                    if (!is_copy(d->t)) {
                        note_g(gk_drop, d->t);
                        note_g(gk_copy, d->t);
                    }
                }
                for (const Type* t : us.sorts) {
                    if (has_cmp_glue(t)) note_g(gk_cmp, t);
                }
                for (const Type* t : us.heaps) {
                    if (!is_copy(t->elem)) note_g(gk_drop, t->elem);
                    if (has_cmp_glue(t->elem)) note_g(gk_cmp, t->elem);
                }
                for (const Type* t : us.slot_maps) {
                    if (!is_copy(t->elem)) {
                        note_g(gk_drop, t->elem);
                        note_g(gk_copy, t->elem);
                    }
                }
                for (const Type* t : us.tables) {
                    const Type* k = table_key(t);
                    if (t->table == TableKind::sorted) {
                        if (has_cmp_glue(k)) note_g(gk_cmp, k);
                        if (!is_copy(k)) { note_g(gk_drop, k); note_g(gk_copy, k); }
                        if (t->kind == TypeKind::map && !is_copy(t->elem)) { note_g(gk_drop, t->elem); note_g(gk_copy, t->elem); }
                    } else {
                        note_g(gk_table, t);
                        if (own_table(t) && hash_glue(k)) note_g(gk_hash, k);
                        if (eq_glue(k)) note_g(gk_eq, k);
                        if (t->table == TableKind::java && prog_.java_ordered.count(k) && has_cmp_glue(k)) note_g(gk_cmp, k);
                        if (!is_copy(k)) note_g(gk_drop, k);
                        if (t->kind == TypeKind::map && !is_copy(t->elem)) note_g(gk_drop, t->elem);
                        if (!is_copy(slot_type(t))) note_g(gk_drop, slot_type(t));
                    }
                }
                for (Item* g : us.fns) {
                    if (!g->is_extern && !owner_unit.count(g) && (g->is_closure || g->origin || g->module->builtin)) {
                        if (visited.insert(g).second) stack.push_back(g);
                    }
                }
            }
        }
        std::vector<const Type*> shared_glue_list[gk_count];
        for (int gk = 0; gk < gk_count; gk++) shared_glue_[gk].clear();
        // Pre-seed cached shared glue so dirty units emit 1-line `extern` prototypes linking
        // against cached `__cx_glue*.o` instead of duplicate definitions.
        if (inc && !incr->cached_shared_glue.empty()) {
            for (const Type* t : prog_.type_order) {
                for (int gk = 0; gk < gk_count; gk++) {
                    if (is_shareable_glue(t, gk) && incr->cached_shared_glue.count(glue_name(t, gk))) {
                        shared_glue_[gk].insert(t);
                    }
                }
            }
        }
        auto add_shared_glue = [&](int gk, const Type* t) {
            if (!t || !is_shareable_glue(t, gk)) return;
            // Only types in prog_.type_order have generated glue (primitives live in calx_rt.h).
            switch (t->kind) {
                case TypeKind::struct_: case TypeKind::enum_: case TypeKind::array: case TypeKind::optional:
                case TypeKind::tuple: case TypeKind::list: case TypeKind::deque: case TypeKind::map: case TypeKind::set:
                case TypeKind::dyn: case TypeKind::slot_map: break;
                default: return;
            }
            if (shared_glue_[gk].insert(t).second) shared_glue_list[gk].push_back(t);
        };
        for (const Type* t : prog_.type_order) {
            for (int gk = 0; gk < gk_count; gk++) {
                auto it = glue_uses[gk].find(t);
                if (it != glue_uses[gk].end() && it->second >= 2) add_shared_glue(gk, t);
            }
        }
        // Transitive closure of shared glue so a shared `cx_drop_Server` calls `extern cx_drop_World`
        // rather than re-emitting 1,700 transitive drops in its own glue shard.
        std::size_t gi[gk_count] = {};
        for (;;) {
            bool progress = false;
            while (gi[gk_drop] < shared_glue_list[gk_drop].size()) {
                progress = true;
                const Type* t = shared_glue_list[gk_drop][gi[gk_drop]++];
                if (t->kind == TypeKind::slot_map) {
                    if (!is_copy(t->elem)) { add_shared_glue(gk_drop, t->elem); add_shared_glue(gk_copy, t->elem); }
                } else if (is_table(t) && t->table == TableKind::sorted) {
                    const Type* k = table_key(t);
                    if (has_cmp_glue(k)) add_shared_glue(gk_cmp, k);
                    if (!is_copy(k)) { add_shared_glue(gk_drop, k); add_shared_glue(gk_copy, k); }
                    if (t->kind == TypeKind::map && !is_copy(t->elem)) { add_shared_glue(gk_drop, t->elem); add_shared_glue(gk_copy, t->elem); }
                } else if (is_table(t)) {
                    const Type* st = slot_type(t);
                    if (!is_copy(st)) add_shared_glue(gk_drop, st);
                    if (t->kind == TypeKind::map && !is_copy(t->elem)) add_shared_glue(gk_drop, t->elem);
                } else {
                    for (const Type* x : held(t)) if (!is_copy(x)) add_shared_glue(gk_drop, x);
                }
            }
            while (gi[gk_copy] < shared_glue_list[gk_copy].size()) {
                progress = true;
                const Type* t = shared_glue_list[gk_copy][gi[gk_copy]++];
                if (t->kind == TypeKind::slot_map) {
                    if (!is_copy(t->elem)) { add_shared_glue(gk_drop, t->elem); add_shared_glue(gk_copy, t->elem); }
                } else if (is_table(t) && t->table == TableKind::sorted) {
                    const Type* k = table_key(t);
                    if (has_cmp_glue(k)) add_shared_glue(gk_cmp, k);
                    if (!is_copy(k)) { add_shared_glue(gk_drop, k); add_shared_glue(gk_copy, k); }
                    if (t->kind == TypeKind::map && !is_copy(t->elem)) { add_shared_glue(gk_drop, t->elem); add_shared_glue(gk_copy, t->elem); }
                } else if (is_table(t)) {
                    const Type* st = slot_type(t);
                    if (!is_copy(st)) add_shared_glue(gk_copy, st);
                    if (t->kind == TypeKind::map && !is_copy(t->elem)) add_shared_glue(gk_copy, t->elem);
                } else {
                    for (const Type* x : held(t)) if (!is_copy(x)) add_shared_glue(gk_copy, x);
                }
            }
            while (gi[gk_eq] < shared_glue_list[gk_eq].size()) {
                progress = true;
                const Type* t = shared_glue_list[gk_eq][gi[gk_eq]++];
                if (!hand(t, prop_equal)) {
                    for (const Type* x : held(t)) {
                        while (x->kind == TypeKind::optional) x = x->elem;
                        if (eq_glue(x)) add_shared_glue(gk_eq, x);
                    }
                }
            }
            while (gi[gk_show] < shared_glue_list[gk_show].size()) {
                progress = true;
                const Type* t = shared_glue_list[gk_show][gi[gk_show]++];
                if (!hand(t, prop_display)) {
                    for (const Type* x : held(t)) if (show_glue(x)) add_shared_glue(gk_show, x);
                }
            }
            while (gi[gk_cmp] < shared_glue_list[gk_cmp].size()) {
                progress = true;
                const Type* t = shared_glue_list[gk_cmp][gi[gk_cmp]++];
                if (!hand(t, prop_order)) {
                    for (const Type* x : held(t)) if (has_cmp_glue(x)) add_shared_glue(gk_cmp, x);
                }
            }
            while (gi[gk_hash] < shared_glue_list[gk_hash].size()) {
                progress = true;
                const Type* t = shared_glue_list[gk_hash][gi[gk_hash]++];
                if (!hand(t, prop_hash)) {
                    for (const Type* x : held(t)) if (hash_glue(x)) add_shared_glue(gk_hash, x);
                }
            }
            while (gi[gk_table] < shared_glue_list[gk_table].size()) {
                progress = true;
                const Type* t = shared_glue_list[gk_table][gi[gk_table]++];
                const Type* k = table_key(t);
                if (own_table(t) && hash_glue(k)) add_shared_glue(gk_hash, k);
                if (eq_glue(k)) add_shared_glue(gk_eq, k);
                if (t->table == TableKind::java && prog_.java_ordered.count(k) && has_cmp_glue(k)) add_shared_glue(gk_cmp, k);
                if (!is_copy(k)) add_shared_glue(gk_drop, k);
                if (t->kind == TypeKind::map && !is_copy(t->elem)) add_shared_glue(gk_drop, t->elem);
                if (!is_copy(slot_type(t))) add_shared_glue(gk_drop, slot_type(t));
            }
            if (!progress) break;
        }
        std::size_t total_shared_glue = 0;
        for (int gk = 0; gk < gk_count; gk++) total_shared_glue += shared_glue_list[gk].size();
        if (total_shared_glue > 0) {
            std::size_t glk = inc                        ? 1
                              : total_shared_glue <= 64  ? 1
                              : total_shared_glue <= 256 ? 4
                                                         : 8;
            std::size_t base = units.size();
            for (std::size_t s = 0; s < glk; s++) {
                UnitSpec u;
                u.file_name = inc ? "__cx_inc_glue.c"
                                  : (glk == 1 ? "__cx_glue.c" : "__cx_glue__s" + std::to_string(s) + ".c");
                u.owner_tag = inc ? "__inc_glue__" : "__glue__";
                units.push_back(std::move(u));
            }
            for (int gk = 0; gk < gk_count; gk++) {
                for (const Type* t : shared_glue_list[gk]) {
                    std::string gn = glue_name(t, gk);
                    std::size_t s = glk == 1 ? 0 : static_cast<std::size_t>(fnv1a(gn) % glk);
                    units[base + s].own_glue[gk].push_back(t);
                    if (incr) incr->out_shared_glue.push_back(std::move(gn));
                }
            }
        }

        std::vector<Plan> plans(units.size());
        // One byte per unit, not `std::vector<bool>`: the planning threads below each set their
        // unit's flag, and bits that share a word are one memory location, so one thread's write
        // could undo another's. A unit whose flag was lost had its calls left out of `external`,
        // and a function only it called from another file came out `static`, so the link failed.
        std::vector<unsigned char> plan_used(units.size(), 0);
        auto build_plan = [&](Emitter& em, std::size_t uid) {
            const UnitSpec& u = units[uid];
            bool any_own_glue = false;
            for (int gk = 0; gk < gk_count; gk++) any_own_glue = any_own_glue || !u.own_glue[gk].empty();
            if (u.own.empty() && !u.has_main && !u.has_exports && !u.has_wasm_hooks && !any_own_glue) return;
            Plan p;
            p.module = u.module;
            p.file_name = u.file_name;
            p.owner_tag = u.owner_tag;
            p.has_main = u.has_main;
            p.has_exports = u.has_exports;
            p.has_wasm_hooks = u.has_wasm_hooks;
            p.all_external = u.sharded && !opt_.release;
            p.is_main_mod = u.is_main_mod;
            for (int gk = 0; gk < gk_count; gk++) p.own_glue[gk] = u.own_glue[gk];
            std::unordered_set<const Item*> seen;
            auto take = [&](Item* g) {
                if (!seen.insert(g).second) return;
                if (g->is_extern) {
                    p.c_fns.push_back(g);
                    return;
                }
                auto ow = owner_unit.find(g);
                if (ow != owner_unit.end()) {
                    if (ow->second == uid) {
                        p.defs.push_back(g);
                    } else {
                        p.externs.push_back(g);
                    }
                    return;
                }
                if (g->is_closure || g->origin || g->module->builtin) {
                    p.defs.push_back(g);
                } else {
                    p.externs.push_back(g);
                }
            };
            for (Item* f : u.own) {
                if (seen.insert(f).second) p.defs.push_back(f);
            }
            if (p.has_exports) {
                for (const Program::Export& x : prog_.exports) take(x.fn);
            }
            if (p.has_main) {
                if (opt_.tests) {
                    for (Item* t : prog_.tests) take(t);
                } else if (prog_.main) {
                    take(prog_.main);
                }
            }
            if (p.has_wasm_hooks) {
                if (prog_.wasm_panic_import) take(prog_.wasm_panic_import);
                if (prog_.wasm_write_import) take(prog_.wasm_write_import);
                if (prog_.wasm_random_import) take(prog_.wasm_random_import);
            }
            // The glue calls what a type writes for itself (D102), which can need more functions
            // and more glue, until nothing new turns up.
            for (std::size_t done = 0;;) {
                for (; done < p.defs.size(); done++) {
                    for (Item* g : fns_.at(p.defs[done]).uses.fns) take(g);
                }
                if (p.defs.empty() && !p.has_main && !p.has_exports && !p.has_wasm_hooks && !any_own_glue) break;
                em.gather(p);
                std::size_t defs = p.defs.size(), externs = p.externs.size();
                for (int prop = 0; prop < kProps; prop++) {
                    for (const Type* t : p.glue[prop]) {
                        if (Item* h = em.hand(t, prop)) take(h);
                    }
                }
                // A `@handle` struct's drop glue calls its `drop` (CLX-332), only where drop is defined here.
                for (const Type* t : p.local_drops) {
                    if (t->kind == TypeKind::struct_ && t->item->drop_fn) take(t->item->drop_fn);
                }
                if (p.defs.size() == defs && p.externs.size() == externs) break;
            }
            plans[uid] = std::move(p);
            plan_used[uid] = 1;
        };
        unsigned plan_threads = units.size() >= 8 ? std::min<unsigned>(static_cast<unsigned>(units.size()), max_threads) : 1;
        if (plan_threads <= 1) {
            for (std::size_t uid = 0; uid < units.size(); uid++) build_plan(*this, uid);
        } else {
            std::atomic<std::size_t> next{0};
            std::vector<std::thread> workers;
            workers.reserve(plan_threads);
            for (unsigned t = 0; t < plan_threads; t++) {
                workers.emplace_back([&] {
                    Emitter w(prog_, sources_, names_, opt_, *shared_);
                    for (;;) {
                        std::size_t uid = next.fetch_add(1, std::memory_order_relaxed);
                        if (uid >= units.size()) break;
                        build_plan(w, uid);
                    }
                });
            }
            for (auto& w : workers) w.join();
        }
        std::unordered_set<const Item*> external;  // functions another file calls
        for (std::size_t uid = 0; uid < units.size(); uid++) {
            if (!plan_used[uid]) continue;
            for (Item* g : plans[uid].externs) external.insert(g);
        }
        if (incr) {
            // An incremental build links these files with objects made earlier, so the two have to
            // agree on which functions are `static`. In a debug build a call from a module's own files
            // doesn't count, since they're all external while it has several, and made together when
            // that changes.
            std::unordered_set<const Item*> noted;
            for (std::size_t uid = 0; uid < units.size(); uid++) {
                if (!plan_used[uid]) continue;
                for (const Item* g : plans[uid].externs) {
                    if (g->origin || g->is_closure || g->module->builtin) continue;
                    if (g->module == plans[uid].module && !opt_.release) continue;
                    // A public std function may have been omitted on the last full build.
                    // A first cross-file call then needs the same fallback as a static function.
                    if (!(trim_std && from_std(g)) && always_external(g, false, g->module == main_module)) continue;
                    if (!noted.insert(g).second) continue;
                    std::string name(g->c_name);
                    if (inc && incr->external_fns.count(name)) continue;
                    if (inc && !owner_unit.count(g) && (opt_.release || !incr->sharded_modules.count(g->module))) {
                        incr->out_needs_full = std::move(name);
                        return {};
                    }
                    incr->out_external_fns.push_back(std::move(name));
                }
            }
            if (inc && !incr->external_fns.empty()) {
                for (const Item* f : to_emit) {
                    if (f->origin || f->is_closure || f->module->builtin) continue;
                    if (incr->external_fns.count(std::string(f->c_name))) external.insert(f);
                }
            }
            // One that only its own shared unit calls is `static` there, so a later build makes its
            // own copy, as it does of one whose code an edit to a closure changes.
            for (const Item* g : shared_gens) {
                if (external.count(g) && !made_for_edited_closure(g)) incr->out_shared_gens.emplace_back(g->c_name);
            }
        }
        double plan_ms = since(t2);
        auto t3 = now();

        std::vector<const Plan*> active_plans;
        std::vector<std::string> active_owners;
        active_plans.reserve(plans.size());
        active_owners.reserve(plans.size());
        std::unordered_set<const Item*> embedded;  // the embedded constants some file reads
        for (std::size_t pi = 0; pi < plans.size(); pi++) {
            const Plan& p = plans[pi];
            bool any_own_glue = false;
            for (int gk = 0; gk < gk_count; gk++) any_own_glue = any_own_glue || !p.own_glue[gk].empty();
            if (p.defs.empty() && !p.has_main && !p.has_exports && !p.has_wasm_hooks && !any_own_glue) continue;
            active_plans.push_back(&p);
            active_owners.push_back(p.owner_tag);
            for (const Item* c : p.all.consts) {
                if (!c->embed_file.empty()) embedded.insert(c);
            }
        }
        std::vector<CFile> files(active_plans.size());
        unsigned asm_threads = active_plans.size() >= 4 ? std::min<unsigned>(static_cast<unsigned>(active_plans.size()), max_threads) : 1;
        if (asm_threads <= 1) {
            for (std::size_t i = 0; i < active_plans.size(); i++) {
                files[i] = assemble_plan_impl(*active_plans[i], external);
            }
        } else {
            parallel_ = true;
            std::atomic<std::size_t> next{0};
            std::vector<std::thread> workers;
            workers.reserve(asm_threads);
            for (unsigned t = 0; t < asm_threads; t++) {
                workers.emplace_back([&] {
                    Emitter w(prog_, sources_, names_, opt_, *shared_);
                    for (;;) {
                        std::size_t i = next.fetch_add(1, std::memory_order_relaxed);
                        if (i >= active_plans.size()) break;
                        files[i] = w.assemble_plan_impl(*active_plans[i], external);
                    }
                });
            }
            for (auto& w : workers) w.join();
            parallel_ = false;
        }
        // Group embedded files per module (so `std.text.ucd`'s 13 tiny tables become one asm TU
        // instead of 13 separate clang spawns), placed before module files so main stays last.
        std::vector<CFile> embeds;
        std::vector<std::string> embed_owners;
        std::vector<std::string> embed_mod_order;
        std::unordered_map<std::string, std::vector<const Item*>> embeds_by_mod;
        for (const Item* c : prog_.consts) {
            if (!embedded.count(c)) continue;
            std::string mk(c->module->prefix);
            if (!embeds_by_mod.count(mk)) embed_mod_order.push_back(mk);
            embeds_by_mod[mk].push_back(c);
        }
        for (const std::string& mk : embed_mod_order) {
            if (inc && incr->cached_embeds.count(mk)) continue;
            CFile ef = embed_group_c(mk, embeds_by_mod[mk]);
            if (incr) incr->out_embed_consts[ef.name] = mk;
            embeds.push_back(std::move(ef));
            embed_owners.emplace_back("__embed__");
        }
        files.insert(files.begin(), std::make_move_iterator(embeds.begin()), std::make_move_iterator(embeds.end()));
        if (incr) {
            incr->out_unit_owner = std::move(embed_owners);
            incr->out_unit_owner.insert(incr->out_unit_owner.end(), active_owners.begin(), active_owners.end());
        }
        double assemble_ms = since(t3);
        if (detail) {
            std::fprintf(stderr, "  [emit] fns: %.1f ms (%zu), consts: %.1f ms, plans: %.1f ms, assemble: %.1f ms (%zu files)\n",
                         fn_ms, prog_.fns.size(), const_ms, plan_ms, assemble_ms, files.size());
        }
        return files;
    }

private:
    struct Plan;
    // The C that calls `f`, a `main` or a test, which takes nothing and returns nothing, though it
    // can fail: then it shows its error on standard error, and exits with status 1 (or returns 1
    // from `cx_run_test_one` when `in_test` is true).
    std::string call_entry(const Item* f, bool in_test = false) {
        const Type* rt = f->result_type;
        if (!rt->is_result) return std::string(f->c_name) + "();\n    ";
        std::string e = "r.u.v1." + variant_field(rt, 1, 0);
        const Type* et = rt->args[1];
        std::string out = ctype(rt) + " r = " + std::string(f->c_name) + "();\n";
        out += "    if (r.tag != 0) {\n        cx_out_to was = cx_err_begin();\n        cx_print_str(" + str_const("error: ") +
               ");\n        " + show_value(et, e) + "\n        cx_print_newline();\n        cx_err_end(was);\n";
        if (!is_copy(et)) out += "        " + drop_fn(et) + "(&" + e + ");\n";
        if (in_test) {
            out += "        return 1;\n    }\n    ";
        } else {
            out += "        cx_exit_status(1);\n        int status = cx_finish();\n        return status ? status : 1;\n    }\n    ";
        }
        return out;
    }

    // The table a `dyn` (CLX-72) calls a type's functions through, which each file that makes a
    // `dyn` of the type defines for itself: the type's own drop and copy, then for each method a
    // function that takes the value's address as `void*` and calls the type's own.
    struct DynTable {
        const Type* dyn;
        const Type* t;
        std::vector<Item*> fns;
        std::string name;
    };

    // What a function's or constant's C names, so each file can declare exactly that.
    struct Uses {
        std::vector<const Type*> types;    // structs, enums, arrays, optionals and tuples
        std::vector<const Type*> fwd_types; // types only named behind a pointer (e.g. extern view params)
        std::vector<Item*> fns;            // the functions it calls
        std::vector<const Item*> consts;   // the constants it reads that C defines
        std::vector<const Type*> names;     // the enums whose variant names it prints
        std::vector<const Type*> eqs;       // the types it compares with a function of their own
        std::vector<const Type*> shows;     // the types it prints with a function of their own
        std::vector<const Type*> cmps;      // the types it orders with a function of their own
        std::vector<const Type*> hashes;    // the types a hand-written `hash` adds with a function of their own
        std::vector<const Type*> sorts;     // the element types of the lists it sorts
        std::vector<const void*> sort_bys;  // the closures, or the function types, `sort_by` calls (CLX-98)
        std::vector<const DynTable*> dyns;  // the tables of the `dyn`s it makes (CLX-72)
        std::vector<const Type*> drops;     // the owning types it actually drops
        std::vector<const Type*> copies;    // the owning types it actually copies
        std::vector<const Type*> tables;    // the map/set types whose table functions it calls
        std::vector<const Type*> heaps;     // the priority queue types whose heap functions it calls
        std::vector<const Type*> slot_maps; // the slot map types whose slot_map functions it calls
        std::unordered_set<const void*> seen;

        bool has(const void* p) const { return seen.count(p) != 0; }
        void add_type(const Type* t) {
            if (seen.insert(t).second) types.push_back(t);
        }
        void add_fwd_type(const Type* t) {
            if (seen.insert(reinterpret_cast<const char*>(t) + 13).second) fwd_types.push_back(t);
        }
        void add_fn(Item* f) {
            if (seen.insert(f).second) fns.push_back(f);
        }
        void add_const(const Item* c) {
            if (seen.insert(c).second) consts.push_back(c);
        }
        void add_name(const Type* t) {
            // Keyed apart from the type itself, which is in `types` too.
            if (seen.insert(reinterpret_cast<const char*>(t) + 1).second) names.push_back(t);
        }
        // Keyed apart from the type itself, like `add_name`.
        void add_eq(const Type* t) {
            if (seen.insert(reinterpret_cast<const char*>(t) + 2).second) eqs.push_back(t);
        }
        void add_show(const Type* t) {
            if (seen.insert(reinterpret_cast<const char*>(t) + 3).second) shows.push_back(t);
        }
        void add_cmp(const Type* t) {
            if (seen.insert(reinterpret_cast<const char*>(t) + 4).second) cmps.push_back(t);
        }
        void add_sort(const Type* t) {
            if (seen.insert(reinterpret_cast<const char*>(t) + 5).second) sorts.push_back(t);
        }
        void add_hash(const Type* t) {
            if (seen.insert(reinterpret_cast<const char*>(t) + 7).second) hashes.push_back(t);
        }
        void add_drop(const Type* t) {
            static_assert(sizeof(Type) >= 16);
            if (seen.insert(reinterpret_cast<const char*>(t) + 8).second) drops.push_back(t);
        }
        void add_copy(const Type* t) {
            if (seen.insert(reinterpret_cast<const char*>(t) + 9).second) copies.push_back(t);
        }
        void add_table(const Type* t) {
            if (seen.insert(reinterpret_cast<const char*>(t) + 10).second) tables.push_back(t);
        }
        void add_heap(const Type* t) {
            if (seen.insert(reinterpret_cast<const char*>(t) + 11).second) heaps.push_back(t);
        }
        void add_slots(const Type* t) {
            if (seen.insert(reinterpret_cast<const char*>(t) + 12).second) slot_maps.push_back(t);
        }
        void add_sort_by(const void* k) {
            if (seen.insert(static_cast<const char*>(k) + 6).second) sort_bys.push_back(k);
        }
        void add_dyn(const DynTable* d) {
            if (seen.insert(d).second) dyns.push_back(d);
        }
        void merge(const Uses& o) {
            for (const Type* t : o.types) add_type(t);
            for (const Type* t : o.fwd_types) add_fwd_type(t);
            for (Item* f : o.fns) add_fn(f);
            for (const Item* c : o.consts) add_const(c);
            for (const Type* t : o.names) add_name(t);
            for (const Type* t : o.eqs) add_eq(t);
            for (const Type* t : o.shows) add_show(t);
            for (const Type* t : o.cmps) add_cmp(t);
            for (const Type* t : o.sorts) add_sort(t);
            for (const void* k : o.sort_bys) add_sort_by(k);
            for (const Type* t : o.hashes) add_hash(t);
            for (const DynTable* d : o.dyns) add_dyn(d);
            for (const Type* t : o.drops) add_drop(t);
            for (const Type* t : o.copies) add_copy(t);
            for (const Type* t : o.tables) add_table(t);
            for (const Type* t : o.heaps) add_heap(t);
            for (const Type* t : o.slot_maps) add_slots(t);
        }
    };

    struct Plan {
        Module* module = nullptr;
        std::string file_name;
        std::string owner_tag;
        bool has_main = false;
        bool has_exports = false;    // a library's main module, which lists what it exports (D123)
        bool has_wasm_hooks = false; // CLX-7: wasm32 optional host hook overrides (`calx_panic`, `calx_write`, `calx_random`)
        bool all_external = false;  // one of a large module's files, in a debug build
        bool is_main_mod = false;
        std::vector<Item*> defs;     // defined here: its own functions, then the instances they reach
        std::vector<Item*> externs;  // written in another module, and called from here
        std::vector<Item*> c_fns;    // C functions called from here
        Uses all;                    // what they use, and the glue that takes
        std::vector<const Type*> own_glue[gk_count];   // shared glue owned (defined non-static) by this unit
        std::vector<const Type*> local_drops;          // drops defined locally in this unit (may call @handle drop_fn)
        std::vector<const Type*> glue[kProps];  // by `Property`, locally-defined glue which may call `hand`
    };

    CFile assemble_plan_impl(const Plan& p, const std::unordered_set<const Item*>& external) {
        bool has_main = p.has_main;
        const Uses& all = p.all;
        printed_ = std::unordered_set<const Type*>(all.names.begin(), all.names.end());
        dropped_ = std::unordered_set<const Type*>(all.drops.begin(), all.drops.end());
        copied_ = std::unordered_set<const Type*>(all.copies.begin(), all.copies.end());
        tables_used_ = std::unordered_set<const Type*>(all.tables.begin(), all.tables.end());
        heaps_used_ = std::unordered_set<const Type*>(all.heaps.begin(), all.heaps.end());
        slots_used_ = std::unordered_set<const Type*>(all.slot_maps.begin(), all.slot_maps.end());
        equated_ = std::unordered_set<const Type*>(all.eqs.begin(), all.eqs.end());
        shown_ = std::unordered_set<const Type*>(all.shows.begin(), all.shows.end());
        hashed_ = std::unordered_set<const Type*>(all.hashes.begin(), all.hashes.end());
        compared_ = std::unordered_set<const Type*>(all.cmps.begin(), all.cmps.end());
        for (int gk = 0; gk < gk_count; gk++) {
            own_glue_set_[gk] = std::unordered_set<const Type*>(p.own_glue[gk].begin(), p.own_glue[gk].end());
        }
        sorted_ = all.sorts;
        sort_bys_ = all.sort_bys;
        tmp_ = 0;
        uses_ = nullptr;

        // Room for the functions' text and some for the rest up front, rather than growing a
        // file of a few MB step by step (CLX-240).
        std::size_t room = std::size_t{1} << 16;
        for (Item* f : p.defs) {
            const FnOut& o = fns_.at(f);
            room += o.helpers.size() + o.directive.size() + 2 * o.sig.size() + o.body.size() + 64;
        }
        out_.clear();
        out_.reserve(room);
        out_ += p.owner_tag == "__glue__" || p.owner_tag == "__inc_glue__"
                    ? "// Generated by calx (glue). Do not edit.\n#include \"calx_rt.h\"\n\n"
                    : "// Generated by calx. Do not edit.\n#include \"calx_rt.h\"\n\n";
        if (sched_) out_ += "void cx_sched_atomic(const void* p, cx_u32 kind, cx_u32 size);\n\n";
        std::vector<const Type*> order = emit_types(all);
        for (const Item* c : prog_.consts) {
            if (!all.has(c)) continue;
            out_ += consts_.at(c).text;
        }
        if (!all.consts.empty()) out_ += "\n";
        // A `@link_name` one's after the rest, so LLVM's one declaration of a C function declared
        // both ways has the types of the declarations every module agrees on (CLX-737).
        for (Item* f : p.c_fns) {
            if (f->link_name.empty()) out_ += c_declaration(f);
        }
        for (Item* f : p.c_fns) {
            if (!f->link_name.empty()) out_ += c_declaration(f);
        }
        for (Item* f : p.externs) {
            const char* attr = f->inline_hint == 3 ? "__attribute__((cold, noinline)) "
                             : f->inline_hint == 2 ? "__attribute__((noinline)) " : "";
            out_ += std::string(attr) + extern_signature(f) + ";\n";
        }
        for (Item* f : p.defs) {
            const char* attr = f->inline_hint == 3 ? "__attribute__((cold, noinline)) "
                             : f->inline_hint == 2 ? "__attribute__((noinline)) " : "";
            out_ += std::string(attr) + linkage(f, p, external) + fns_.at(f).sig + ";\n";
        }
        for (Item* f : p.externs) {
            if (f->export_c) out_ += export_c_declaration(f);
        }
        for (Item* f : p.defs) {
            if (f->export_c) out_ += export_c_declaration(f);
        }
        out_ += "\n";
        // After the functions' declarations, as a type's glue can call what it writes for itself.
        out_ += kNoDebugPush;
        emit_glue(order);
        for (const DynTable* d : all.dyns) out_ += dyn_table_text(*d);
        out_ += kNoDebugPop;
        for (Item* f : p.defs) {
            const FnOut& o = fns_.at(f);
            // `main` stays a function of its own, so a stack trace from a release build still
            // shows it rather than C's `main`, which it's called from once.
            const char* keep = f == prog_.main || f->inline_hint == 2 ? "__attribute__((noinline)) "
                             : f->inline_hint == 3 ? "__attribute__((cold, noinline)) "
                             : f->inline_hint == 1 ? "__attribute__((always_inline)) " : "";
            out_ += o.helpers;
            out_ += o.directive;
            out_ += keep;
            out_ += linkage(f, p, external);
            out_ += o.sig;
            out_ += o.body;
            if (f->export_c && !f->origin) out_ += export_c_definition(f);
            if (f == prog_.on_load && opt_.staticlib) out_ += on_load_definition(f);
        }
        // C can call this program's functions on threads of its own (CLX-333).
        const char* foreign = prog_.c_exports.empty() ? "" : "cx_foreign_threads();\n    ";
        if (has_main && opt_.tests) {
            // CLX-87: `calx test` runs tests either one per process (`--calx-test=N`) or in a
            // persistent worker loop (`--calx-test-worker=R,W`). Without an arg, it lists its tests.
            out_ += "static int cx_run_test_one(cx_i64 cx_which) {\n    switch (cx_which) {\n";
            for (std::size_t i = 0; i < prog_.tests.size(); i++) {
                out_ += "    case " + std::to_string(i) + ": {\n        cx_test_named(" +
                        str_const(names_.text(prog_.tests[i]->name)) + ");\n    " + call_entry(prog_.tests[i], true) + "return 0;\n    }\n";
            }
            out_ += "    default:\n";
            for (const Item* t : prog_.tests) {
                out_ += "        cx_print_str(" + str_const(names_.text(t->name)) + ");\n        cx_print_newline();\n";
            }
            out_ += "        return 0;\n    }\n}\n";
            out_ += "int main(int argc, char** argv) {\n    cx_i64 cx_which = cx_test_start(argc, argv);\n    " +
                    std::string(foreign) +
                    "if (cx_which == -2) {\n        for (;;) {\n            cx_i64 cx_next = cx_test_worker_next();\n"
                    "            if (cx_next < 0) break;\n            int cx_st = cx_run_test_one(cx_next);\n"
                    "            if (cx_test_worker_done(cx_st)) return 0;\n        }\n        return cx_finish();\n    }\n"
                    "    int cx_st = cx_run_test_one(cx_which);\n    if (cx_st != 0) {\n        cx_exit_status(cx_st);\n"
                    "        int status = cx_finish();\n        return status ? status : cx_st;\n    }\n"
                    "    return cx_finish();\n}\n";
        } else if (has_main && opt_.wasm32) {
            out_ += "__attribute__((export_name(\"main\"), visibility(\"default\"))) int cx_wasm_main(void) {\n    cx_start(0, 0);\n    " +
                    call_entry(prog_.main) + "return cx_finish();\n}\n";
        } else if (has_main) {
            out_ += "int main(int argc, char** argv) {\n    cx_start(argc, argv);\n    " + std::string(foreign) +
                    call_entry(prog_.main) + "return cx_finish();\n}\n";
        }
        if (p.has_wasm_hooks) {
            if (prog_.wasm_panic_import) {
                out_ += "void cx_wasm_panic_hook(const cx_u8* msg, cx_usize msg_len, const cx_u8* loc, cx_usize loc_len) {\n    " +
                        std::string(prog_.wasm_panic_import->c_name) + "(msg, msg_len, loc, loc_len);\n}\n";
            }
            if (prog_.wasm_write_import) {
                out_ += "void cx_wasm_write_hook(cx_u32 stream, const cx_u8* ptr, cx_usize len) {\n    " +
                        std::string(prog_.wasm_write_import->c_name) + "(stream, ptr, len);\n}\n";
            }
            if (prog_.wasm_random_import) {
                out_ += "void cx_wasm_random_hook(cx_u8* ptr, cx_usize len) {\n    " +
                        std::string(prog_.wasm_random_import->c_name) + "(ptr, len);\n}\n";
            }
        }
        if (p.has_exports) out_ += exports();
        CFile res{p.file_name, std::move(out_)};
        out_.clear();
        return res;
    }

    // Everything a file's functions use, and only the glue they actually reach.
    void gather(Plan& p) {
        Uses all;
        std::unordered_set<const Type*> own_g[gk_count];
        for (int gk = 0; gk < gk_count; gk++) {
            own_g[gk].insert(p.own_glue[gk].begin(), p.own_glue[gk].end());
        }
        auto is_local_glue = [&](const Type* t, int gk) {
            return own_g[gk].count(t) != 0 || !shared_glue_[gk].count(t);
        };
        for (const Type* t : p.own_glue[gk_drop]) all.add_drop(t);
        for (const Type* t : p.own_glue[gk_copy]) all.add_copy(t);
        for (const Type* t : p.own_glue[gk_eq]) all.add_eq(t);
        for (const Type* t : p.own_glue[gk_show]) all.add_show(t);
        for (const Type* t : p.own_glue[gk_hash]) all.add_hash(t);
        for (const Type* t : p.own_glue[gk_cmp]) all.add_cmp(t);
        for (const Type* t : p.own_glue[gk_table]) all.add_table(t);
        for (Item* f : p.defs) {
            all.merge(fns_.at(f).sig_uses);
            all.merge(fns_.at(f).uses);
        }
        // An extern prototype's `view` / `mut` parameters are pointers (`const T*` / `T*`) and only
        // need a forward declaration of `T`, not its struct body or element types.
        for (Item* f : p.externs) {
            all.add_type(f->result_type);
            for (const Param& q : f->params) {
                if (q.local->is_view) all.add_fwd_type(q.local->type);
                else all.add_type(q.local->type);
            }
        }
        // A C function's declaration names its types, such as the `extern "C" fn` `qsort` takes,
        // which nothing else in the file may (CLX-333).
        for (Item* f : p.c_fns) {
            all.add_type(f->result_type);
            for (const Param& q : f->params) all.add_type(q.local->type);
        }
        // A constant's value can name other constants.
        for (std::size_t i = 0; i < all.consts.size(); i++) all.merge(consts_.at(all.consts[i]).uses);
        // A `main` that fails shows its error, and so does a test (CLX-393). Under `calx test`, C's
        // `main` runs a test instead of the file's `main`, which it may not have.
        if (p.has_main) {
            std::vector<const Item*> entries;
            if (opt_.tests) entries.assign(prog_.tests.begin(), prog_.tests.end());
            else if (prog_.main) entries.push_back(prog_.main);
            for (const Item* f : entries) {
                const Type* rt = f->result_type;
                if (!rt->is_result) continue;
                all.add_type(rt);
                if (show_glue(rt->args[1])) all.add_show(rt->args[1]);
                else if (rt->args[1]->kind == TypeKind::enum_) all.add_name(rt->args[1]);
                if (!is_copy(rt->args[1])) all.add_drop(rt->args[1]);
            }
        }
        for (const DynTable* d : all.dyns) {
            all.add_type(d->dyn);
            all.add_type(d->t);
            if (!is_copy(d->t)) {
                all.add_drop(d->t);
                all.add_copy(d->t);
            }
        }
        for (const Type* t : all.sorts) {
            if (has_cmp_glue(t)) all.add_cmp(t);
        }

        // Fixed-point closure over exact glue uses; extern shared glue stops expansion here.
        std::vector<const Type*> local_drops, local_eqs, local_shows, local_cmps, local_hashes;
        std::size_t i_drop = 0, i_copy = 0, i_table = 0, i_heap = 0, i_slot = 0;
        std::size_t i_eq = 0, i_show = 0, i_cmp = 0, i_hash = 0;
        for (;;) {
            bool progress = false;
            while (i_drop < all.drops.size()) {
                progress = true;
                const Type* t = all.drops[i_drop++];
                if (drops_messages(t)) all.add_drop(t->elem);
                if (!is_local_glue(t, gk_drop)) continue;
                all.add_type(t);
                local_drops.push_back(t);
                if (t->kind == TypeKind::slot_map) {
                    all.add_slots(t);
                } else if (is_table(t) && t->table == TableKind::sorted) {
                    all.add_table(t);
                } else if (is_table(t)) {
                    const Type* st = slot_type(t);
                    if (!is_copy(st)) all.add_drop(st);
                    if (t->kind == TypeKind::map && !is_copy(t->elem)) all.add_drop(t->elem);
                } else {
                    for (const Type* x : held(t)) {
                        if (!is_copy(x)) all.add_drop(x);
                    }
                }
            }
            while (i_copy < all.copies.size()) {
                progress = true;
                const Type* t = all.copies[i_copy++];
                all.add_type(t);
                if (!is_local_glue(t, gk_copy)) continue;
                if (t->kind == TypeKind::slot_map) {
                    all.add_slots(t);
                } else if (is_table(t) && t->table == TableKind::sorted) {
                    all.add_table(t);
                } else if (is_table(t)) {
                    const Type* st = slot_type(t);
                    if (!is_copy(st)) all.add_copy(st);
                    if (t->kind == TypeKind::map && !is_copy(t->elem)) all.add_copy(t->elem);
                } else {
                    for (const Type* x : held(t)) {
                        if (!is_copy(x)) all.add_copy(x);
                    }
                }
            }
            while (i_table < all.tables.size()) {
                progress = true;
                const Type* t = all.tables[i_table++];
                all.add_type(t);
                const Type* k = table_key(t);
                if (t->table == TableKind::sorted) {
                    if (has_cmp_glue(k)) all.add_cmp(k);
                    if (!is_copy(k)) {
                        all.add_drop(k);
                        all.add_copy(k);
                    }
                    if (t->kind == TypeKind::map && !is_copy(t->elem)) {
                        all.add_drop(t->elem);
                        all.add_copy(t->elem);
                    }
                } else if (!is_local_glue(t, gk_table)) {
                    if (eq_glue(k)) all.add_eq(k);
                    if (own_table(t) && inline_put(t)) {
                        if (hash_glue(k)) all.add_hash(k);
                        if (!is_copy(k)) all.add_drop(k);
                        if (t->kind == TypeKind::map && !is_copy(t->elem)) all.add_drop(t->elem);
                    }
                } else {
                    if (own_table(t) && hash_glue(k)) all.add_hash(k);
                    if (eq_glue(k)) all.add_eq(k);
                    if (t->table == TableKind::java && prog_.java_ordered.count(k) && has_cmp_glue(k)) all.add_cmp(k);
                    if (!is_copy(k)) all.add_drop(k);
                    if (t->kind == TypeKind::map && !is_copy(t->elem)) all.add_drop(t->elem);
                    const Type* st = slot_type(t);
                    if (!is_copy(st)) all.add_drop(st);
                }
            }
            while (i_heap < all.heaps.size()) {
                progress = true;
                const Type* t = all.heaps[i_heap++];
                all.add_type(t);
                if (!is_copy(t->elem)) all.add_drop(t->elem);
                if (has_cmp_glue(t->elem)) all.add_cmp(t->elem);
            }
            while (i_slot < all.slot_maps.size()) {
                progress = true;
                const Type* t = all.slot_maps[i_slot++];
                all.add_type(t);
                if (!is_copy(t->elem)) {
                    all.add_drop(t->elem);
                    all.add_copy(t->elem);
                }
            }
            while (i_eq < all.eqs.size()) {
                progress = true;
                const Type* t = all.eqs[i_eq++];
                all.add_type(t);
                if (!is_local_glue(t, gk_eq)) continue;
                local_eqs.push_back(t);
                if (is_table(t)) all.add_table(t);
                // The set's or map's own functions, which ask for this too, can be in another file.
                if (own_table(t) && hash_glue(table_key(t))) all.add_hash(table_key(t));
                if (t->kind == TypeKind::slot_map) all.add_slots(t);
                if (!hand(t, prop_equal)) {
                    for (const Type* x : held(t)) {
                        if (eq_glue(x)) all.add_eq(x);
                    }
                }
            }
            while (i_show < all.shows.size()) {
                progress = true;
                const Type* t = all.shows[i_show++];
                all.add_type(t);
                if (!is_local_glue(t, gk_show)) continue;
                local_shows.push_back(t);
                if (is_table(t) && t->table == TableKind::sorted) all.add_table(t);
                if (t->kind == TypeKind::slot_map) all.add_slots(t);
                if (!hand(t, prop_display)) {
                    for (const Type* x : held(t)) {
                        if (show_glue(x)) all.add_show(x);
                        else if (x->kind == TypeKind::enum_) all.add_name(x);
                    }
                }
            }
            while (i_cmp < all.cmps.size()) {
                progress = true;
                const Type* t = all.cmps[i_cmp++];
                all.add_type(t);
                if (!is_local_glue(t, gk_cmp)) continue;
                local_cmps.push_back(t);
                if (!hand(t, prop_order)) {
                    for (const Type* x : held(t)) {
                        if (has_cmp_glue(x)) all.add_cmp(x);
                    }
                }
            }
            while (i_hash < all.hashes.size()) {
                progress = true;
                const Type* t = all.hashes[i_hash++];
                all.add_type(t);
                if (!is_local_glue(t, gk_hash)) continue;
                local_hashes.push_back(t);
                if (hand(t, prop_hash)) {
                    if (prog_.hasher) all.add_type(prog_.hasher);
                } else {
                    for (const Type* x : held(t)) {
                        if (hash_glue(x)) all.add_hash(x);
                    }
                }
            }
            if (!progress) break;
        }
        for (const Type* t : all.names) all.add_type(t);
        std::vector<const Type*> java_order;
        std::unordered_set<const Type*> java_seen;
        for (const Type* x : all.tables) {
            if (own_table(x) || x->table == TableKind::sorted) continue;
            const Type* k = table_key(x);
            while (k->kind == TypeKind::list) k = k->elem;
            if (hand(k, prop_java_hash) && java_seen.insert(k).second) java_order.push_back(k);
        }
        p.local_drops = std::move(local_drops);
        p.glue[prop_equal] = std::move(local_eqs);
        p.glue[prop_display] = std::move(local_shows);
        p.glue[prop_hash] = std::move(local_hashes);
        p.glue[prop_order] = std::move(local_cmps);
        p.glue[prop_java_hash] = std::move(java_order);
        p.all = std::move(all);
    }

    // What a struct or an enum writes for a derived property, which its glue calls (D102).
    Item* hand(const Type* t, int prop) const {
        auto it = prog_.hand[prop].find(t);
        return it == prog_.hand[prop].end() ? nullptr : it->second;
    }

    // A call of the hand-written `f` on the glue's own parameters, each a value, so a view's
    // address is taken.
    static std::string call_hand(const Item* f, std::initializer_list<std::string> args) {
        std::string s = std::string(f->c_name) + "(";
        std::size_t i = 0;
        for (const std::string& a : args) {
            if (i) s += ", ";
            s += (f->params[i].local && f->params[i].local->is_view ? "&" : "") + a;
            i++;
        }
        return s + ")";
    }

    struct FnOut {
        std::string directive;  // the `#line` before it
        std::string sig;        // its signature, without `static`
        Uses sig_uses;
        std::string body;       // from its `{` to its `}`
        Uses uses;
        std::string helpers;    // what goes before it: its `parallel for` bodies, as functions
    };

    struct ConstOut {
        std::string text;
        Uses uses;
    };

public:
    // --- what each part of the program uses, for `Reach` ----------------------------------------

    static std::string hash_strings(const std::vector<std::string>& text) {
        return hash_hex(std::vector<std::string_view>(text.begin(), text.end()));
    }

    static Reached reach_of(std::initializer_list<const Uses*> all, const std::vector<std::string>& text) {
        Reached r;
        r.hash = hash_strings(text);
        std::unordered_set<const void*> seen;
        auto add_type = [&](const Type* t) {
            if (t && seen.insert(t).second) r.types.push_back(t);
        };
        for (const Uses* u : all) {
            for (const Item* g : u->fns) {
                if (seen.insert(g).second) r.fns.push_back(g);
            }
            for (const Item* c : u->consts) {
                if (seen.insert(c).second) r.consts.push_back(c);
            }
            for (const auto* list : {&u->types, &u->names, &u->eqs, &u->shows, &u->cmps, &u->hashes, &u->sorts, &u->drops,
                                     &u->copies, &u->tables, &u->heaps, &u->slot_maps}) {
                for (const Type* t : *list) add_type(t);
            }
            r.shown.insert(r.shown.end(), u->shows.begin(), u->shows.end());
            for (const auto* list : {&u->eqs, &u->cmps, &u->hashes, &u->sorts}) {
                r.compared.insert(r.compared.end(), list->begin(), list->end());
            }
            for (const Type* t : u->tables) r.compared.push_back(table_key(t));
            for (const Type* t : u->heaps) r.compared.push_back(t->elem);
            // A pointer or a view it only passes on: what's behind it isn't used here, but what a
            // drop or a comparison elsewhere does with it is noted there.
            for (const DynTable* d : u->dyns) {
                add_type(d->dyn);
                add_type(d->t);
            }
        }
        return r;
    }

    Reached reach_fn(Item* f) {
        if (f->is_extern) {
            Reached r;
            r.hash = hash_strings({c_declaration(f)});
            return r;
        }
        // The emitter writes `isolate` and the rest itself, and what they call is a closure's type.
        FnOut o = emit_fn(f);
        // The name C calls it by, and what's around the call.
        std::string exported = f->export_c && !f->origin ? export_c_definition(f) : std::string();
        Reached r = reach_of({&o.sig_uses, &o.uses}, {o.directive, o.sig, o.body, o.helpers, exported});
        // C's `main` shows the error of one that fails.
        if ((f == prog_.main || f->is_test) && f->result_type->is_result) r.shown.push_back(f->result_type->args[1]);
        return r;
    }

    Reached reach_const(Item* c) {
        ConstOut o = emit_const(c);
        std::string bytes;
        if (!c->embed_file.empty()) read_file(std::string(c->embed_file), bytes);
        return reach_of({&o.uses}, {o.text, bytes});
    }

    // What a value of `t` holds, and what its drop, its `==` and the rest that's written for it call.
    // The C for those follows from what's hashed here, and from the version of the compiler.
    Reached reach_type(const Type* t) {
        Reached r;
        r.c_name = ctype(t);
        std::vector<std::string> own = {r.c_name, std::to_string(static_cast<int>(t->kind)), std::to_string(t->length),
                                        std::to_string(static_cast<int>(t->table))};
        auto add = [&](const Type* x) {
            if (!x) return;
            own.push_back(ctype(x));
            r.types.push_back(x);
        };
        auto call = [&](const Item* f) {
            if (!f) return;
            own.push_back(std::string(f->c_name));
            r.fns.push_back(f);
        };
        if (t->kind == TypeKind::struct_ && t->item) {
            own.push_back(t->item->c_union ? "a C union" : t->item->repr_c ? "as C has it" : "");
            own.push_back(t->item->is_handle ? "handle" : "");
            for (const FieldDecl& f : t->item->fields) {
                own.push_back(std::string(text(f.name)));
                add(f.resolved);
            }
            call(t->item->drop_fn);
        } else if (t->kind == TypeKind::enum_ && t->item) {
            own.push_back(t->repr ? ctype(t->repr) : std::string());
            for (const VariantDecl& v : t->item->variants) {
                own.push_back(std::string(text(v.name)) + "=" + std::to_string(v.tag) + " " + std::to_string(v.types.size()));
                for (const FieldDecl& f : v.fields) own.push_back(std::string(text(f.name)));
                for (const Type* x : v.types) add(x);
            }
        } else if (t->kind == TypeKind::dyn) {
            // A call says only which place in the table it takes, so which method is there goes in here.
            for (const Item* m : (t->item->origin ? t->item->origin : t->item)->members) {
                if (m->kind == ItemKind::fn) own.push_back(std::string(text(m->name)));
            }
            for (std::uint8_t mode : t->modes) own.push_back(std::to_string(mode));
        } else if (t->kind != TypeKind::fn_) {
            for (const Type* x : held(t)) add(x);
            if (t->kind == TypeKind::sender || t->kind == TypeKind::receiver) add(t->elem);
            if (t->kind == TypeKind::closure) call(t->item);
        }
        for (int prop = 0; prop < kProps; prop++) {
            if (prop != prop_display) call(hand(t, prop));
        }
        r.hash = hash_strings(own);
        return r;
    }

    Reached reach_shown(const Type* t) {
        Reached r;
        r.c_name = ctype(t);
        std::vector<std::string> own = {r.c_name};
        if (const Item* h = hand(t, prop_display)) {
            own.push_back(std::string(h->c_name));
            r.fns.push_back(h);
        } else {
            // How it's written follows from its own hash, which whatever shows it has too.
            own.push_back("derived");
            r.shown = held(t);
        }
        r.hash = hash_strings(own);
        return r;
    }

    // --- the C a contract is checked on, for contracts.cpp ---------------------------------------

    Lowered lower(const std::vector<Item*>& roots) {
        sched_ = false;  // what the function does itself, without what std.schedule adds to watch it
        lowering_ = true;
        Lowered out;
        for (Item* c : prog_.consts) consts_.emplace(c, emit_const(c));
        Plan p;
        std::unordered_set<const Item*> seen;
        std::unordered_set<const Item*> emitted(prog_.fns.begin(), prog_.fns.end());
        auto take = [&](Item* f) {
            if (!seen.insert(f).second) return;
            if (f->is_closure && !emitted.count(f)) {
                out.dead.push_back(f);
                return;
            }
            if (f->is_extern) {
                p.c_fns.push_back(f);
                return;
            }
            Lowered::Fn fn;
            fn.item = f;
            spots_ = &fn.spots;
            noted_.clear();
            log_.clear();
            notes_ = 0;
            FnOut o = emit_fn(f);
            spots_ = nullptr;
            fn.text = o.helpers + o.sig + o.body;
            out.fns.push_back(std::move(fn));
            fns_.insert_or_assign(f, std::move(o));
            p.defs.push_back(f);
        };
        for (Item* f : roots) take(f);
        // The tables of every `dyn` in the program that these use, whoever makes them, held by a
        // function of no name.
        Item tables;
        std::unordered_set<const DynTable*> have;
        bool all_tables = false;
        for (std::size_t done = 0;;) {
            for (; done < p.defs.size(); done++) {
                std::vector<Item*> uses = fns_.at(p.defs[done]).uses.fns;
                for (Item* g : uses) take(g);
            }
            gather(p);
            std::size_t defs = p.defs.size();
            for (std::size_t i = 0; i < p.all.consts.size(); i++) {
                std::vector<Item*> uses = consts_.at(p.all.consts[i]).uses.fns;
                for (Item* g : uses) take(g);
            }
            for (int prop = 0; prop < kProps; prop++) {
                for (const Type* t : p.glue[prop]) {
                    if (Item* h = hand(t, prop)) take(h);
                }
            }
            for (const Type* t : p.local_drops) {
                if (t->kind == TypeKind::struct_ && t->item->drop_fn) take(t->item->drop_fn);
            }
            bool more = false;
            for (const Type* t : p.all.types) {
                if (t->kind != TypeKind::dyn) continue;
                if (!all_tables) {
                    all_tables = true;
                    for (Item* f : prog_.fns) {
                        if (!seen.count(f)) (void)emit_fn(f);
                    }
                }
                for (const auto& [key, d] : dyn_tables_) {
                    if (d->dyn != t || !have.insert(d.get()).second) continue;
                    if (fns_.emplace(&tables, FnOut{}).second) p.defs.push_back(&tables);
                    fns_.at(&tables).uses.add_dyn(d.get());
                    std::vector<Item*> fns = d->fns;
                    for (Item* g : fns) take(g);
                    more = true;
                }
            }
            if (!more && p.defs.size() == defs) break;
        }
        for (const Type* t : p.all.types) out.types.emplace(part(t), t);
        out.c_fns.assign(p.c_fns.begin(), p.c_fns.end());
        p.defs.clear();
        out.glue = assemble_plan_impl(p, {}).text;
        for (const Type* t : p.all.drops) {
            if (!drops_messages(t)) continue;
            out.glue += "static void " + drop_fn(t) + "(cx_Receiver* p) {\n    cx_drop_Receiver(p);\n    " + drop_fn(t->elem) + "(p);\n}\n";
            out.types.emplace("Receiver_" + part(t->elem), t);
        }
        fns_.erase(&tables);
        return out;
    }

    // Notes where the calls in a piece of C come from, but for those a part of it has noted since
    // there were `since` notes. What's only on the way to a panic isn't one, which only the whole of
    // an `assert` shows, so its parts' notes go then.
    void note(std::string_view c, std::size_t since, Lowered::Spot at) {
        std::vector<std::string> calls = c_calls(c);
        if (c.find("cx_panic_begin(") != std::string_view::npos) {
            std::unordered_set<std::string_view> kept(calls.begin(), calls.end());
            for (std::size_t i = since; i < log_.size(); i++) {
                if (log_[i].empty() || log_[i][0] == '(' || kept.count(log_[i])) continue;
                (*spots_)[log_[i]].pop_back();
                log_[i].clear();
            }
        }
        for (std::string& name : calls) {
            auto [it, fresh] = noted_.try_emplace(name, 0);
            if (!fresh && it->second > since) continue;
            it->second = ++notes_;
            log_.push_back(name);
            (*spots_)[std::move(name)].push_back(at);
        }
    }

    // Every table there is, which takes the C of every function not looked at yet.
    template <class Known>
    std::vector<Reach::Table> reach_tables(const Known& known) {
        for (Item* f : prog_.fns) {
            if (!known(f)) (void)emit_fn(f);
        }
        for (Item* c : prog_.consts) {
            if (!known(c)) (void)emit_const(c);
        }
        std::vector<Reach::Table> out;
        for (const auto& [key, d] : dyn_tables_) out.push_back({d->dyn, d->fns});
        return out;
    }

private:
    // A C function's prototype. Its C name goes to the linker through an asm label, so the Calx
    // name it's called by in C can't meet anything a header declares.
    std::string c_declaration(const Item* f) const {
        // The C function's own name: the function's, or what `@link_name` gives (CLX-737).
        std::string_view fname = f->link_name.empty() ? text(f->name) : f->link_name;
        // In a library, a runtime function is a pointer the header declares, filled in from the
        // program's when the program opens the library (D123).
        if (opt_.library && f->link_name.empty() && fname.substr(0, 3) == "cx_") {
            return "#define " + std::string(f->c_name) + " " + std::string(fname) + "\n";
        }
        bool never = f->result_type->kind == TypeKind::never;
        std::string attrs;
        if (never) attrs += "__attribute__((noreturn)) ";
        bool wasm_import = false;
        if (opt_.wasm32) {
            bool is_std = !f->module || f->module->builtin ||
                          (!f->module->name.parts.empty() && text(f->module->name.parts[0]) == "std");
            bool is_freestanding_c = fname == "memcpy" || fname == "memmove" || fname == "memset" ||
                                     fname == "memcmp" || fname == "memchr" || fname == "strlen";
            if (!f->import_module.empty()) {
                wasm_import = true;
                std::string imp_name = f->import_name.empty() ? std::string(fname) : std::string(f->import_name);
                attrs += "__attribute__((import_module(" + c_string_literal(f->import_module) + "), import_name(" +
                         c_string_literal(imp_name) + "))) ";
            } else if (!is_std && !is_freestanding_c) {
                wasm_import = true;
                attrs += "__attribute__((import_module(\"env\"), import_name(" + c_string_literal(fname) + "))) ";
            }
        }
        std::string params;
        for (std::size_t i = 0; i < f->params.size(); i++) {
            if (i) params += ", ";
            params += ctype(f->params[i].local->type);
        }
        if (f->params.empty()) params = "void";
        bool alias = !f->link_name.empty();
        std::string s = attrs + "extern " + ctype(f->result_type) + " " +
                        std::string(alias ? f->link_c_name : f->c_name) + "(" + params + ")";
        s += wasm_import ? ";\n" : " __asm__(CX_SYMBOL(\"" + std::string(sched_name(fname)) + "\"));\n";
        if (!alias) return s;
        // CLX-737: another declaration of the same C function can have other types, and LLVM
        // keeps one declaration of it, whose attributes it would apply to these calls too, such as
        // `memmove`'s that it writes only through its pointer parameters, which integer addresses
        // aren't. A call through a pointer it can't see into knows nothing of them.
        return s + "static " + ctype(f->result_type) + " (*const volatile " + std::string(f->c_name) + ")(" + params + ")" +
               (never ? " __attribute__((noreturn))" : "") + " = &" + std::string(f->link_c_name) + ";\n";
    }

    // CLX-333, CLX-334: the function C calls for an `@export_c` one, by the name it's exported as,
    // which the linker gets from an asm label, as a C function's name is. It checks the runtime is
    // running, then calls the Calx function, whose C types are C's own.
    std::string export_c_name(const Item* f) const { return "cx_xc_" + std::string(f->export_name); }

    std::string export_c_head(const Item* f) const {
        std::string attr = opt_.wasm32
            ? "__attribute__((export_name(" + c_string_literal(f->export_name) + "), visibility(\"default\"))) "
            : "CX_EXPORT_C ";
        std::string s = attr + ctype(f->result_type) + " " + export_c_name(f) + "(";
        for (std::size_t i = 0; i < f->params.size(); i++) {
            if (i) s += ", ";
            s += ctype(f->params[i].local->type) + " cx_a" + std::to_string(i);
        }
        if (f->params.empty()) s += "void";
        return s + ")";
    }

    std::string export_c_declaration(const Item* f) const {
        if (opt_.wasm32) return export_c_head(f) + ";\n";
        return export_c_head(f) + " __asm__(CX_SYMBOL(\"" + std::string(f->export_name) + "\"));\n";
    }

    std::string export_c_definition(const Item* f) const {
        bool unit = f->result_type->kind == TypeKind::unit;
        if (opt_.staticlib) return export_c_caught(f, unit);
        std::string call = std::string(f->c_name) + "(";
        for (std::size_t i = 0; i < f->params.size(); i++) call += (i ? ", cx_a" : "cx_a") + std::to_string(i);
        call += ")";
        if (opt_.wasm32) {
            return export_c_head(f) + " {\n    " + (unit ? call + ";\n" : "return " + call + ";\n") + "}\n";
        }
        std::string head = export_c_head(f) + " {\n    cx_export_enter(" + c_string_literal(f->export_name) + ");\n    ";
        return head + "int cx_activation = cx_callback_enter(" + (f->export_host ? "1" : "0") + ");\n    " +
               (unit ? "" : ctype(f->result_type) + " cx_result = ") + call + ";\n    cx_callback_leave(cx_activation);\n" +
               (unit ? "" : "    return cx_result;\n") + "}\n";
    }

    // CLX-407: in a static library, the Calx function runs inside `cx_staticlib_call`, which
    // catches a panic in it and gives 0, so the call returns to C with `on_panic`'s value, or the
    // result type's zero, rather than ending the host's process. The arguments, and the result, go
    // through a struct of the call's own, since `cx_staticlib_call` takes one pointer. Its name
    // mustn't start with `cx_lib_`: C that names one of those opens libraries (D123), and the
    // build links every part of the runtime for it.
    std::string export_c_caught(const Item* f, bool unit) const {
        std::string n(f->export_name);
        std::string args = "cx_xa_" + n, thunk = "cx_xt_" + n;
        std::string fields, init, call = std::string(f->c_name) + "(";
        for (std::size_t i = 0; i < f->params.size(); i++) {
            std::string a = "a" + std::to_string(i);
            fields += "    " + ctype(f->params[i].local->type) + " " + a + ";\n";
            init += (i ? ", ." : ".") + a + " = cx_" + a;
            call += (i ? ", cx_x->" : "cx_x->") + a;
        }
        call += ")";
        if (!unit) fields += "    " + ctype(f->result_type) + " r;\n";
        std::string s;
        if (fields.empty()) {
            s += "static void " + thunk + "(void* cx_p) {\n    (void)cx_p;\n    " + call + ";\n}\n";
        } else {
            s += "typedef struct {\n" + fields + "} " + args + ";\n";
            s += "static void " + thunk + "(void* cx_p) {\n    " + args + "* cx_x = (" + args + "*)cx_p;\n    " +
                 (unit ? call : "cx_x->r = " + call) + ";\n}\n";
        }
        s += export_c_head(f) + " {\n";
        s += fields.empty() ? "    void* cx_x = 0;\n" : "    " + args + " cx_x = {" + init + "};\n";
        std::string failed = unit ? "return;" : "return " + export_c_on_panic(f) + ";";
        s += "    if (!cx_staticlib_call(" + c_string_literal(f->export_name) + ", " + thunk + ", " + (fields.empty() ? "cx_x" : "&cx_x") +
             ")) " + failed + "\n";
        if (!unit) s += "    return cx_x.r;\n";
        return s + "}\n";
    }

    // CLX-736: what the runtime calls, through `cx_staticlib_call` as an `@export_c` function's
    // thunk is, to run a C-ABI library's `@on_load` function as the system loads the library.
    // `__cx_load.c` points `cx_on_load` at it.
    std::string on_load_definition(const Item* f) const {
        return "void cx_on_load_run(void* cx_p) {\n    (void)cx_p;\n    " + std::string(f->c_name) + "();\n}\n";
    }

    // What an `@export_c` function gives C when its library panics inside it: `on_panic`'s value,
    // or its result type's zero.
    std::string export_c_on_panic(const Item* f) const {
        std::string t = ctype(f->result_type);
        const Expr* e = f->export_on_panic;
        if (!e || !e->has_bits) return "(" + t + ")0";
        char bits[32];
        std::snprintf(bits, sizeof bits, "0x%llxull", static_cast<unsigned long long>(e->const_bits));
        return "(" + t + ")" + bits;
    }

    // Functions are `static` unless another unit calls them now or could call them on an
    // incremental rebuild without recompiling this unit (a sharded module's helpers, or another
    // module's `pub` / interface / drop functions). Keeping private functions in unsharded entry
    // units `static` lets clang inline and drop them without leaving dead-stripped external
    // symbols that break Apple dsymutil's inlined-frame DWARF on macOS. A release build keeps a
    // sharded module's helpers `static` too, and if a later edit calls one from another file, the
    // program is emitted in full (`out_needs_full`).
    static std::string linkage(const Item* f, const Plan& p, const std::unordered_set<const Item*>& external) {
        return external.count(f) || always_external(f, p.all_external, p.is_main_mod) ? "" : "static ";
    }

    // Whether a function isn't `static` whatever calls it, given how its module is emitted.
    static bool always_external(const Item* f, bool sharded, bool is_main_mod) {
        if (f->exported || f->export_c) return true;
        if (f->is_closure || f->origin || f->module->builtin) return false;
        return sharded || (!is_main_mod && (f->is_pub || f->interface_item != nullptr ||
                                            (f->impl_type && f->impl_type->item && f->impl_type->item->drop_fn == f)));
    }

    // Whether an instance is made for a closure written in a function that isn't generic. Its name
    // comes from the closure's, which stays the same when an edit changes the closure, and such an
    // edit doesn't take a full build. An edit to generic code does.
    static bool made_for_edited_closure(const Item* f) {
        if (f->is_closure) {
            const Item* in = f->closure_in;
            if (!in || (!in->is_closure && !in->origin && !in->module->builtin)) return true;
            return made_for_edited_closure(in);
        }
        for (const Type* t : f->type_args) {
            if (holds_edited_closure(t)) return true;
        }
        return false;
    }
    static bool holds_edited_closure(const Type* t) {
        if (t->kind == TypeKind::closure) return made_for_edited_closure(t->item);
        for (const Type* a : t->args) {
            if (holds_edited_closure(a)) return true;
        }
        return false;
    }

    // --- names and types ---------------------------------------------------------------------

    static bool is_single_ptr_box(const Type* t) {
        return t && t->kind == TypeKind::list && (t->boxed || t->shared);
    }
    static bool is_niche_opt(const Type* t) {
        return t && t->kind == TypeKind::optional && is_single_ptr_box(t->elem);
    }
    // Whether a value of `t` may start with a struct of no fields, whose `{0}` C doesn't take.
    static bool starts_empty(const Type* t) {
        if (t->kind == TypeKind::array) return starts_empty(t->elem);
        if (t->kind == TypeKind::tuple) return std::any_of(t->elems.begin(), t->elems.end(), starts_empty);
        if (t->kind != TypeKind::struct_) return false;
        const Slice<FieldDecl>& fields = t->item->fields;
        return fields.empty() || std::any_of(fields.begin(), fields.end(), [](const FieldDecl& f) { return f.resolved && starts_empty(f.resolved); });
    }
    static std::string opt_has(const Type* t, const std::string& at, bool is_ptr = false) {
        std::string dot = is_ptr ? "->" : ".";
        return is_niche_opt(t) ? "(" + at + dot + "v.ptr != 0)" : at + dot + "has";
    }
    static std::string opt_clear(const Type* t, const std::string& at) {
        return is_niche_opt(t) ? at + ".v.ptr = 0" : at + ".has = 0";
    }
    static std::string opt_some_init(const Type* t, const std::string& ctype_t, const std::string& v) {
        return is_niche_opt(t) ? "(" + ctype_t + "){ .v = " + v + " }"
                               : "(" + ctype_t + "){ .v = " + v + ", .has = 1 }";
    }
    static std::string opt_mark_has(const Type* t, const std::string& r) {
        return is_niche_opt(t) ? "" : r + ".has = 1; ";
    }

    std::string_view text(Name n) const { return names_.text(n); }

    std::string ident(Name n) const {
        std::string_view s = text(n);
        // `a?.m()`'s value, `?1`, which the checker names so code can't (CLX-282).
        if (!s.empty() && s[0] == '?') return "cx_qv" + std::string(s.substr(1));
        if (c_reserved().count(s) || s.find("__") != std::string_view::npos || s.rfind("cx_", 0) == 0) {
            return "cx_v_" + std::string(s);
        }
        return std::string(s);
    }

    std::string local_name(const Local* l) const {
        if (auto it = aliases_.find(l); it != aliases_.end()) return it->second;
        if (!l->name) {
            // A value the ownership pass holds for a `match`, `if let`, `let` or `for`.
            auto it = hidden_names_.find(l);
            if (it != hidden_names_.end()) return it->second;
            return hidden_names_.emplace(l, "cx_h" + std::to_string(hidden_names_.size() + 1)).first->second;
        }
        return ident(l->name);
    }

    std::string ctype(const Type* t) const {
        if (uses_) {
            switch (t->kind) {
                case TypeKind::struct_: case TypeKind::enum_: case TypeKind::array: case TypeKind::optional:
                case TypeKind::tuple: case TypeKind::list: case TypeKind::deque: case TypeKind::map: case TypeKind::set:
                case TypeKind::fn_: case TypeKind::dyn: case TypeKind::slot_map: uses_->add_type(t); break;
                default: break;
            }
        }
        switch (t->kind) {
            case TypeKind::unit:
            case TypeKind::never:
            case TypeKind::param:  // only in generic definitions, which aren't emitted
            case TypeKind::length:  // only an instance's argument, never a value's type
            case TypeKind::error: return "void";
            case TypeKind::bool_: return "cx_bool";
            case TypeKind::int_: return t->is_usize ? "cx_usize" : "cx_" + std::string(t->name);
            case TypeKind::char_: return "cx_char";
            case TypeKind::rune: return "cx_rune";
            case TypeKind::float_: return t->bits == 32 ? "cx_f32" : "cx_f64";
            case TypeKind::simd: return "cx_" + std::string(t->name);
            case TypeKind::str: return "cx_str";
            case TypeKind::string: return "cx_String";
            case TypeKind::arena: return "cx_Arena";
            case TypeKind::sender: return "cx_Sender";
            case TypeKind::receiver: return "cx_Receiver";
            case TypeKind::thread: return "cx_Thread";
            case TypeKind::library: return "cx_Library";
            case TypeKind::handle: return "cx_handle";
            case TypeKind::pointer: return ctype(t->elem) + (t->is_const ? " const*" : "*");
            // The addresses of what it captures, which its function reads (CLX-98).
            case TypeKind::closure: return "const void* const*";
            case TypeKind::struct_: return std::string(t->item->c_name);
            case TypeKind::enum_: return std::string(t->item->c_name);
            case TypeKind::array:
            case TypeKind::optional:
            case TypeKind::tuple:
            case TypeKind::list:
            case TypeKind::deque:
            case TypeKind::map:
            case TypeKind::set:
            case TypeKind::fn_:
            case TypeKind::slot_map:
            case TypeKind::dyn: return compound_name(t);
        }
        return "void";
    }

    // Arrays, optionals and tuples are named after what they hold, `cx_opt_i32`, `cx_arr3_f64`,
    // so a file's text doesn't change when another module makes new types. Two that would spell
    // the same name are told apart by a number.
    const std::string& compound_name(const Type* t) const {
        if (auto it = compound_names_.find(t); it != compound_names_.end()) return it->second;
        std::string s;
        switch (t->kind) {
            case TypeKind::array: s = "cx_arr" + std::to_string(t->length) + "_" + part(t->elem); break;
            case TypeKind::optional: s = "cx_opt_" + part(t->elem); break;
            case TypeKind::list: s = (t->heap ? "cx_heap_" : t->shared ? "cx_shared_" : t->boxed ? "cx_box_" : t->arena_list ? "cx_alist_" : "cx_list_") + part(t->elem); break;
            case TypeKind::deque: s = "cx_deque_" + part(t->elem); break;
            case TypeKind::slot_map: s = "cx_slots_" + part(t->elem); break;
            case TypeKind::map: s = table_prefix(t) + "map_" + part(t->key) + "_" + part(t->elem); break;
            case TypeKind::set: s = table_prefix(t) + "set_" + part(t->elem); break;
            case TypeKind::fn_:
                // `cx_fn_i32_mList_i32__bool`: each parameter with its mode, then the result.
                s = t->c_abi ? "cx_cfn" : t->unsafe_fn ? "cx_ufn" : "cx_fn";
                for (std::size_t i = 0; i < t->elems.size(); i++) {
                    s += std::string("_") + (t->modes[i] == 1 ? "m" : t->modes[i] == 2 ? "o" : "") + part(t->elems[i]);
                }
                s += "__" + (t->elem->kind == TypeKind::unit ? std::string("unit") : part(t->elem));
                break;
            case TypeKind::dyn: {
                // `cx_dyn_Shape`, `cx_dyn_Into_i64`: the interface and its arguments.
                const Item* g = t->item->origin ? t->item->origin : t->item;
                s = "cx_dyn_" + std::string(text(g->name));
                for (const Type* a : t->item->type_args) s += "_" + part(a);
                break;
            }
            default:
                s = "cx_tup" + std::to_string(t->elems.size());
                for (const Type* e : t->elems) s += "_" + part(e);
                break;
        }
        if (s.size() > 96) {
            std::uint64_t h = 1469598103934665603ull;
            for (unsigned char c : s) h = (h ^ c) * 1099511628211ull;
            char buf[17];
            std::snprintf(buf, sizeof buf, "%016llx", static_cast<unsigned long long>(h));
            s = s.substr(0, 72) + "_" + buf;
        }
        std::string name = s;
        for (int i = 2; !compound_used_.insert(name).second; i++) name = s + "_" + std::to_string(i);
        return compound_names_.emplace(t, std::move(name)).first->second;
    }

    std::string part(const Type* t) const {
        switch (t->kind) {
            case TypeKind::struct_: case TypeKind::enum_: return std::string(t->item->c_name);
            case TypeKind::array: case TypeKind::optional: case TypeKind::tuple: case TypeKind::list:
            case TypeKind::deque: case TypeKind::map: case TypeKind::set: case TypeKind::fn_: case TypeKind::dyn:
            case TypeKind::slot_map:
                return compound_name(t).substr(3);
            case TypeKind::handle: return "handle";
            case TypeKind::string: return "String";
            case TypeKind::arena: return "Arena";
            case TypeKind::sender: return "Sender";
            case TypeKind::receiver: return "Receiver";
            case TypeKind::thread: return "Thread";
            case TypeKind::library: return "Library";
            case TypeKind::int_: return t->is_usize ? "usize" : std::string(t->name);
            case TypeKind::float_: return t->bits == 32 ? "f32" : "f64";
            case TypeKind::simd: return std::string(t->name);
            case TypeKind::bool_: return "bool";
            case TypeKind::char_: return "char";
            case TypeKind::rune: return "rune";
            case TypeKind::str: return "str";
            default: return "x";
        }
    }

    // The C name of a variant's `k`th value: its field's name, or `f0`, `f1` for unnamed values.
    std::string variant_field(const Type* t, std::uint32_t i, std::size_t k) const {
        const VariantDecl& v = t->item->variants[i];
        return v.has_fields ? ident(v.fields[k].name) : "f" + std::to_string(k);
    }

    // `.x` or `.f0`: a field of a struct, or an element of a tuple.
    std::string member(const Type* t, std::uint32_t index) const {
        if (t->kind == TypeKind::tuple) return ".f" + std::to_string(index);
        return "." + ident(t->item->fields[index].name);
    }

    static Type* member_type(const Type* t, std::uint32_t index) {
        if (t->kind == TypeKind::tuple) return t->elems[index];
        return t->item->fields[index].resolved;
    }

    // The function that gives a data-less enum's variant name, for printing.
    std::string enum_name_fn(const Type* t) const {
        if (uses_) uses_->add_name(t);
        return "cx_name__" + std::string(t->item->c_name);
    }

    // The target bit width of an integer or float type (`usize` is 32 bits on wasm32 and armv7-linux, 64 bits elsewhere).
    int bits_of(const Type* t) const { return t->is_usize ? (opt_.ptr32 ? 32 : 64) : t->bits; }
    // The unsigned type arithmetic on `t` happens in, so overflow wraps (D63's integer rules).
    static const char* wide_unsigned(const Type* t) { return t->is_usize ? "cx_usize" : t->bits == 64 ? "cx_u64" : "cx_u32"; }
    static const char* unsigned_of(const Type* t) {
        if (t->is_usize) return "cx_usize";
        switch (t->bits) {
            case 8: return "cx_u8";
            case 16: return "cx_u16";
            case 32: return "cx_u32";
            default: return "cx_u64";
        }
    }
    // The runtime's suffix for a type's helpers: `cx_div_i32` and the like.
    static std::string helper(const Type* t) {
        if (t->is_usize) return "usize";
        if (t->kind == TypeKind::float_) return t->bits == 32 ? "f32" : "f64";
        return std::string(t->name);
    }

    // Every type the file uses, emitting full `struct` definitions only for types needed complete
    // and forward `typedef struct T T;` across pointer barriers (`List`, `Map`, `Deque`, `Box`,
    // `Pointer`, `fn`, `dyn`) so untouched nested types don't bloat every shard.
    static bool is_named_type(const Type* t) {
        switch (t->kind) {
            case TypeKind::struct_: case TypeKind::enum_: case TypeKind::array: case TypeKind::optional:
            case TypeKind::tuple: case TypeKind::list: case TypeKind::deque: case TypeKind::map: case TypeKind::set:
            case TypeKind::fn_: case TypeKind::dyn: case TypeKind::slot_map: return true;
            default: return false;
        }
    }

    std::vector<const Type*> emit_types(const Uses& all) {
        std::unordered_set<const Type*> forward, complete, direct;
        std::function<void(const Type*)> add_fwd = [&](const Type* t) {
            if (!t) return;
            if (t->kind == TypeKind::pointer) {
                add_fwd(t->elem);
                return;
            }
            if (!is_named_type(t)) return;
            if (!forward.insert(t).second) return;
            if (t->kind == TypeKind::fn_) {
                for (const Type* e : t->elems) add_fwd(e);
                add_fwd(t->elem);
            }
        };
        std::function<void(const Type*)> add_complete = [&](const Type* t) {
            if (!t) return;
            if (t->kind == TypeKind::pointer) {
                add_fwd(t->elem);
                return;
            }
            if (!is_named_type(t)) return;
            add_fwd(t);
            if (!complete.insert(t).second) return;
            switch (t->kind) {
                case TypeKind::struct_:
                    for (const FieldDecl& f : t->item->fields) add_complete(f.resolved);
                    break;
                case TypeKind::enum_:
                    for (const VariantDecl& v : t->item->variants) for (const Type* x : v.types) add_complete(x);
                    break;
                case TypeKind::array:
                case TypeKind::optional:
                    add_complete(t->elem);
                    break;
                case TypeKind::tuple:
                    for (const Type* e : t->elems) add_complete(e);
                    break;
                case TypeKind::list:
                case TypeKind::deque:
                    add_fwd(t->elem);
                    break;
                case TypeKind::map:
                case TypeKind::set:
                    if (t->table == TableKind::fastutil) add_fwd(slot_type(t));
                    break;
                case TypeKind::fn_:
                    for (const Type* e : t->elems) add_fwd(e);
                    add_fwd(t->elem);
                    break;
                default: break;
            }
        };
        auto add_direct = [&](const Type* t) {
            if (!t) return;
            if (t->kind == TypeKind::pointer) {
                add_fwd(t->elem);
                return;
            }
            if (!is_named_type(t)) return;
            add_complete(t);
            if (!direct.insert(t).second) return;
            switch (t->kind) {
                case TypeKind::list:
                case TypeKind::deque:
                case TypeKind::slot_map:
                case TypeKind::set:
                    add_complete(t->elem);
                    break;
                case TypeKind::map:
                    add_complete(t->key);
                    add_complete(t->elem);
                    add_complete(t->entry);
                    break;
                case TypeKind::dyn:
                    for (const Type* ft : t->elems) {
                        add_complete(ft->elem);
                        for (const Type* e : ft->elems) add_complete(e);
                    }
                    break;
                default: break;
            }
        };
        for (const Type* t : all.fwd_types) add_fwd(t);
        for (const Type* t : all.types) add_direct(t);
        for (const Type* t : all.tables) add_direct(t);
        for (const Type* t : all.heaps) add_direct(t);
        for (const Type* t : all.slot_maps) add_direct(t);
        for (const Type* t : all.sorts) add_direct(t);
        for (const DynTable* d : all.dyns) {
            add_direct(d->dyn);
            add_direct(d->t);
        }
        for (const Type* t : all.drops) {
            if (!shared_glue_[gk_drop].count(t) || own_glue_set_[gk_drop].count(t)) add_direct(t);
            else add_fwd(t);
        }
        for (const Type* t : all.copies) {
            if (!shared_glue_[gk_copy].count(t) || own_glue_set_[gk_copy].count(t)) add_direct(t);
            else add_complete(t);
        }
        for (const Type* t : all.eqs) {
            if (!shared_glue_[gk_eq].count(t) || own_glue_set_[gk_eq].count(t)) add_direct(t);
            else add_complete(t);
        }
        for (const Type* t : all.shows) {
            if (!shared_glue_[gk_show].count(t) || own_glue_set_[gk_show].count(t)) add_direct(t);
            else add_complete(t);
        }
        for (const Type* t : all.hashes) {
            if (!shared_glue_[gk_hash].count(t) || own_glue_set_[gk_hash].count(t)) add_direct(t);
            else add_complete(t);
        }
        for (const Type* t : all.cmps) {
            if (!shared_glue_[gk_cmp].count(t) || own_glue_set_[gk_cmp].count(t)) add_direct(t);
            else add_complete(t);
        }
        for (const Type* t : all.names) add_complete(t);

        std::vector<const Type*> order;
        for (const Type* t : prog_.type_order) {
            if (forward.count(t)) order.push_back(t);
        }
        emit_type_defs(order, complete, direct);
        return order;
    }

    void emit_type_defs(const std::vector<const Type*>& order, const std::unordered_set<const Type*>& complete,
                        const std::unordered_set<const Type*>& direct) {
        // Each is declared first, so a list can point to any of them.
        for (const Type* t : order) {
            if (t->kind == TypeKind::fn_) continue;
            if (t->kind == TypeKind::enum_ && !t->has_data) {
                out_ += "typedef " + ctype(t->repr) + " " + ctype(t) + ";\n";
            } else {
                out_ += "typedef struct " + ctype(t) + " " + ctype(t) + ";\n";
            }
            if (is_table(t) && t->table == TableKind::java) out_ += "typedef struct " + jnode(t) + " " + jnode(t) + ";\n";
        }
        // A function type needs only the names of what it takes and gives, and comes after the
        // function types it mentions (D122).
        for (const Type* t : order) {
            if (t->kind != TypeKind::fn_) continue;
            std::string ps;
            for (std::size_t i = 0; i < t->elems.size(); i++) {
                if (i) ps += ", ";
                ps += param_ctype(t->elems[i], static_cast<ParamMode>(t->modes[i]));
            }
            out_ += "typedef " + ctype(t->elem) + " (*" + ctype(t) + ")(" + (ps.empty() ? std::string("void") : ps) + ");\n";
        }
        for (const Type* t : order) {
            if (!complete.count(t)) continue;
            switch (t->kind) {
                case TypeKind::array:
                    out_ += "struct " + ctype(t) + " { " + ctype(t->elem) + " v[" + std::to_string(t->length) + "]; };\n";
                    break;
                case TypeKind::optional:
                    if (is_niche_opt(t)) {
                        out_ += "struct " + ctype(t) + " { " + ctype(t->elem) + " v; };\n";
                    } else if (starts_empty(t->elem)) {
                        out_ += "struct " + ctype(t) + " { cx_bool has; " + ctype(t->elem) + " v; };\n";
                    } else {
                        out_ += "struct " + ctype(t) + " { " + ctype(t->elem) + " v; cx_bool has; };\n";
                    }
                    break;
                case TypeKind::list:
                    if (is_single_ptr_box(t)) {
                        out_ += "struct " + ctype(t) + " { " + ctype(t->elem) + "* ptr; };\n";
                    } else {
                        // An arena list holds its arena's state, which it grows from (D114).
                        out_ += "struct " + ctype(t) + " { " + ctype(t->elem) + "* ptr; cx_usize len; cx_usize cap;" +
                                (t->arena_list ? " cx_arena_state* arena;" : "") + " };\n";
                    }
                    break;
                case TypeKind::deque:
                    // A list's buffer as a ring, from `head` round to just before it, so a list's
                    // literal is a deque's too (D110).
                    out_ += "struct " + ctype(t) + " { " + ctype(t->elem) + "* ptr; cx_usize len; cx_usize cap; cx_usize head; };\n";
                    break;
                case TypeKind::slot_map:
                    // Its slots, which `calx_slots.h` defines once every type is, the head of the
                    // free ones' list, and how many hold values (CLX-69).
                    out_ += "struct " + ctype(t) + " { struct " + ctype(t) + "_slot* ptr; cx_usize len; cx_usize cap; cx_u32 free; cx_u32 count; };\n";
                    break;
                case TypeKind::dyn:
                    // The value's address, on the heap or where it is, and its type's table.
                    out_ += "struct " + ctype(t) + " { void* data; const struct " + ctype(t) + "_vt* vt; };\n";
                    break;
                case TypeKind::map:
                case TypeKind::set:
                    if (t->table == TableKind::sorted) {
                        // A B+ tree: its root, its first and last leaves, its keys, and how many
                        // levels of inner nodes it has (D112).
                        out_ += "struct " + ctype(t) + " { void* root; void* first; void* last; cx_usize len; cx_u32 height; };\n";
                        break;
                    }
                    if (t->table == TableKind::fastutil) {
                        // The slots, a hash word for each when the keys aren't integers, and the
                        // runtime's header (D107).
                        out_ += "struct " + ctype(t) + " { " + ctype(slot_type(t)) +
                                "* slots; cx_u32* hash; union { cx_ohead h; struct { cx_u32 n, mask, len, max_fill, min_n; cx_f32 f; cx_bool zero; }; }; };\n";
                        break;
                    }
                    if (t->table == TableKind::java) {
                        // The runtime's table, with its nodes' type (D105).
                        out_ += "struct " + ctype(t) + " { union { cx_jtable t; struct { cx_i32* heads; " + jnode(t) +
                                "* nodes; cx_jtnode* tree; cx_i32* order; cx_u32 len, cap, thr, used, room, spare; }; }; };\n";
                        break;
                    }
                    // The control bytes, with the slots before them, the slot count less one, the
                    // values in it, and how many more fit before it must grow (D94). A linked
                    // table keeps its list after its control bytes (D109), and can't have more
                    // than 2^31 slots, so its counts are `cx_u32`s and the whole is 24 bytes, as
                    // a `List`'s is (CLX-234).
                    out_ += "struct " + ctype(t) + " { cx_u8* ctrl; cx_usize mask; " +
                            (t->table == TableKind::linked ? "cx_u32 len, growth;" : "cx_usize len, growth;") + " };\n";
                    break;
                case TypeKind::tuple:
                    out_ += "struct " + ctype(t) + " {";
                    for (std::size_t i : align_order(t->elems.size(), [&](std::size_t k) { return t->elems[k]; })) {
                        out_ += " " + ctype(t->elems[i]) + " f" + std::to_string(i) + ";";
                    }
                    out_ += " };\n";
                    break;
                case TypeKind::struct_: {
                    // Pack fields by alignment descending (stable within each alignment class) to
                    // eliminate internal padding; every struct initializer in emitted C uses
                    // designated initializers, and only an `@repr(c)` struct, whose fields stay in
                    // their order, crosses C FFI.
                    std::vector<std::size_t> idx = field_layout(t);
                    // C's structs are read through pointers cast from others' types, as Vulkan's
                    // `pNext` is, which clang would take for never reaching the same memory.
                    out_ += t->item->repr_c ? "struct __attribute__((may_alias)) " : "struct ";
                    out_ += ctype(t) + (t->item->c_union ? " { union {" : " {");
                    for (std::size_t i : idx) {
                        const FieldDecl& f = t->item->fields[i];
                        out_ += " " + ctype(f.resolved) + " " + ident(f.name) + ";";
                    }
                    out_ += t->item->c_union ? " }; };\n" : " };\n";
                    if (t->item->repr_c) {
                        // What the header promises C, said of the struct this C uses.
                        CLayout l = c_layout(t, opt_.ptr32 ? 4 : 8);
                        out_ += "_Static_assert(sizeof(struct " + ctype(t) + ") == " + std::to_string(l.size) + ", \"" +
                                std::string(t->item->repr_name) + "\");\n";
                        out_ += "_Static_assert(_Alignof(struct " + ctype(t) + ") == " + std::to_string(l.align) + ", \"" +
                                std::string(t->item->repr_name) + " has another alignment here\");\n";
                        for (std::size_t i = 0; i < l.offsets.size(); i++) {
                            out_ += "_Static_assert(__builtin_offsetof(struct " + ctype(t) + ", " + ident(t->item->fields[i].name) +
                                    ") == " + std::to_string(l.offsets[i]) + ", \"" + std::string(t->item->repr_name) + "\");\n";
                        }
                    }
                    break;
                }
                case TypeKind::enum_: {
                    if (!t->has_data) break;
                    out_ += "struct " + ctype(t) + " { " + ctype(t->repr) + " tag; union {";
                    const Slice<VariantDecl>& vs = t->item->variants;
                    for (std::uint32_t i = 0; i < vs.size(); i++) {
                        if (vs[i].types.empty()) continue;
                        out_ += " struct {";
                        for (std::size_t k : align_order(vs[i].types.size(), [&](std::size_t j) { return vs[i].types[j]; })) {
                            out_ += " " + ctype(vs[i].types[k]) + " " + variant_field(t, i, k) + ";";
                        }
                        out_ += " } v" + std::to_string(i) + ";";
                    }
                    out_ += " } u; };\n";
                    break;
                }
                default: break;
            }
        }
        // A Java table's nodes and a String-keyed own map's `_kv` slots hold their values, so they
        // come once every directly-used type is complete (CLX-316).
        for (const Type* t : order) {
            if (!direct.count(t)) continue;
            if (is_table(t) && t->table == TableKind::java) {
                out_ += "struct " + jnode(t) + " { cx_i32 hash; cx_i32 next; " + ctype(slot_type(t)) + " v; };\n";
            } else if (t->kind == TypeKind::map && own_table(t) && skey(t)) {
                std::string s = slot_ctype(t);
                out_ += "typedef struct " + s + " { cx_skey f0; " + ctype(t->elem) + " f1; } " + s + ";\n";
            }
        }
        // A `dyn`'s table: drop, which frees the value too, copy, which makes a new one, then
        // each method, which takes the value's address first (CLX-72).
        for (const Type* t : order) {
            if (t->kind != TypeKind::dyn || !direct.count(t)) continue;
            out_ += "struct " + ctype(t) + "_vt { void (*drop)(void*); void* (*copy)(const void*);";
            for (std::size_t k = 0; k < t->elems.size(); k++) {
                const Type* ft = t->elems[k];
                out_ += " " + ctype(ft->elem) + " (*m" + std::to_string(k) + ")(" +
                        (static_cast<ParamMode>(t->modes[k]) == ParamMode::mut ? "void*" : "const void*");
                for (std::size_t i = 0; i < ft->elems.size(); i++) {
                    out_ += ", " + param_ctype(ft->elems[i], static_cast<ParamMode>(ft->modes[i]));
                }
                out_ += ");";
            }
            out_ += " };\n";
        }
        for (const Type* t : order) {
            if (t->kind != TypeKind::enum_ || t->has_data || !printed_.count(t)) continue;
            out_ += "static cx_str " + enum_name_fn(t) + "(" + ctype(t) + " v) {\n    switch (v) {\n";
            for (const VariantDecl& v : t->item->variants) {
                out_ += "        case " + int_const(t->repr, v.tag) + ": return " + str_const(text(v.name)) + ";\n";
            }
            out_ += "    }\n    return " + str_const("") + ";\n}\n";
        }
        if (!order.empty()) out_ += "\n";
    }

    // --- drop, copy and show ---------------------------------------------------------------------

    // Every type in the file that owns memory gets a function that frees it and one that copies
    // it, all `static inline`, so the unused ones cost nothing. The types the file compares or
    // prints, and those they hold, get a function that does that: the derived `Equal` and
    // `Display`, which go through each value in turn.
    // The glue and the runtime's templates have no debug information, so code inlined from them
    // takes the Calx line it was called from, which is what debuggers and stack traces show.
    static constexpr const char* kNoDebugPush = "#pragma clang attribute push (__attribute__((nodebug)), apply_to = hasType(functionType))\n";
    static constexpr const char* kNoDebugPop = "#pragma clang attribute pop\n";
    static std::string no_debug(const std::string& text) { return kNoDebugPush + text + kNoDebugPop; }

    void emit_glue(const std::vector<const Type*>& order) {
        std::vector<const Type*> drops, copies, eqs, shows, hashes, cmps, tables, heaps, slot_maps;
        for (const Type* t : order) {
            if (t->heap && heaps_used_.count(t)) heaps.push_back(t);
            if (t->kind == TypeKind::slot_map && slots_used_.count(t)) slot_maps.push_back(t);
            if (!is_copy(t) && dropped_.count(t)) drops.push_back(t);
            if (!is_copy(t) && copied_.count(t)) copies.push_back(t);
            if (equated_.count(t)) eqs.push_back(t);
            if (shown_.count(t)) shows.push_back(t);
            if (hashed_.count(t)) hashes.push_back(t);
            if (compared_.count(t)) cmps.push_back(t);
            if (is_table(t) && tables_used_.count(t)) tables.push_back(t);
        }
        if (drops.empty() && copies.empty() && eqs.empty() && shows.empty() && hashes.empty() && cmps.empty() &&
            tables.empty() && heaps.empty() && sorted_.empty() && sort_bys_.empty() && slot_maps.empty()) {
            return;
        }
        auto is_shared_ext = [&](const Type* t, int gk) { return shared_glue_[gk].count(t) && !own_glue_set_[gk].count(t); };
        auto glue_link = [&](const Type* t, int gk) -> const char* {
            if (!shared_glue_[gk].count(t)) return "static inline ";
            return own_glue_set_[gk].count(t) ? "" : "extern ";
        };
        for (const Type* t : drops) {
            std::string c = ctype(t);
            out_ += std::string(glue_link(t, gk_drop)) + "void " + drop_fn(t) + "(" + c + "* p);\n";
        }
        for (const Type* t : copies) {
            std::string c = ctype(t);
            out_ += std::string(glue_link(t, gk_copy)) + c + " " + copy_fn(t) + "(const " + c + "* p);\n";
        }
        for (const Type* t : eqs) out_ += std::string(glue_link(t, gk_eq)) + "cx_bool " + eq_fn(t) + "(const " + ctype(t) + "* a, const " + ctype(t) + "* b);\n";
        for (const Type* t : shows) out_ += std::string(glue_link(t, gk_show)) + "void " + show_fn(t) + "(" + ctype(t) + " v);\n";
        for (const Type* t : hashes) out_ += std::string(glue_link(t, gk_hash)) + "cx_u64 " + hash_fn(t) + "(" + ctype(t) + " v);\n";
        for (const Type* t : cmps) out_ += std::string(glue_link(t, gk_cmp)) + "int " + cmp_fn(t) + "(" + ctype(t) + " a, " + ctype(t) + " b);\n";
        auto table_link = [&](const Type* t) -> const char* {
            if (!shared_glue_[gk_table].count(t)) return "static ";
            return own_glue_set_[gk_table].count(t) ? "" : "extern ";
        };
        for (const Type* t : tables) out_ += table_decls(t, table_link(t));
        for (const Type* t : heaps) out_ += heap_decls(t);
        for (const Type* t : slot_maps) out_ += slots_decls(t);
        for (const Type* t : drops) {
            if (is_shared_ext(t, gk_drop)) continue;
            out_ += std::string(glue_link(t, gk_drop)) + "void " + drop_fn(t) + "(" + ctype(t) + "* p) {\n" + drop_body(t) + "}\n";
        }
        for (const Type* t : copies) {
            if (is_shared_ext(t, gk_copy)) continue;
            out_ += std::string(glue_link(t, gk_copy)) + ctype(t) + " " + copy_fn(t) + "(const " + ctype(t) + "* p) {\n" + copy_body(t) + "}\n";
        }
        for (const Type* t : eqs) {
            if (is_shared_ext(t, gk_eq)) continue;
            out_ += std::string(glue_link(t, gk_eq)) + "cx_bool " + eq_fn(t) + "(const " + ctype(t) + "* a, const " + ctype(t) + "* b) {\n" + eq_body(t) + "}\n";
        }
        for (const Type* t : shows) {
            if (is_shared_ext(t, gk_show)) continue;
            out_ += std::string(glue_link(t, gk_show)) + "void " + show_fn(t) + "(" + ctype(t) + " v) {\n" + show_body(t) + "}\n";
        }
        for (const Type* t : hashes) {
            if (is_shared_ext(t, gk_hash)) continue;
            out_ += std::string(glue_link(t, gk_hash)) + "cx_u64 " + hash_fn(t) + "(" + ctype(t) + " v) {\n" + hash_body(t) + "}\n";
        }
        for (const Type* t : cmps) {
            if (is_shared_ext(t, gk_cmp)) continue;
            out_ += std::string(glue_link(t, gk_cmp)) + "int " + cmp_fn(t) + "(" + ctype(t) + " a, " + ctype(t) + " b) {\n" + cmp_body(t) + "}\n";
        }
        for (const Type* t : tables) out_ += table_bodies(t, table_link(t), is_shared_ext(t, gk_table));
        for (const Type* t : sorted_) out_ += sort_bodies(t);
        for (const void* k : sort_bys_) out_ += sort_by_bodies_.at(k);
    }

    // --- ordering and sorting (D96) ------------------------------------------------------------

    using Parts = std::vector<std::pair<std::string, const Type*>>;  // members, as `.x` or `.f0`, and their types

    // A unit enum is ordered as its variants are declared. When their values go up in that order,
    // as they do unless the enum sets them otherwise, comparing the values is enough.
    static bool tags_in_order(const Type* t) {
        const Slice<VariantDecl>& vs = t->item->variants;
        for (std::size_t i = 1; i < vs.size(); i++) {
            bool up = t->repr->is_signed ? static_cast<std::int64_t>(vs[i].tag) > static_cast<std::int64_t>(vs[i - 1].tag)
                                         : vs[i].tag > vs[i - 1].tag;
            if (!up) return false;
        }
        return true;
    }

    // Whether ordering the type takes a function of its own.
    bool has_cmp_glue(const Type* t) const {
        if (hand(t, prop_order)) return true;
        if (t->kind == TypeKind::enum_ && !t->has_data) return !tags_in_order(t);
        return has_glue(t);
    }

    // Whether values `cmp` calls equal are the same value, so a sort needn't keep them in order:
    // the type's `Order` is derived, and so is that of everything it holds (D102).
    bool exact_order(const Type* t, std::unordered_set<const Type*>& seen) const {
        if (hand(t, prop_order)) return false;
        if (!seen.insert(t).second) return true;
        for (const Type* x : held(t)) {
            if (!exact_order(x, seen)) return false;
        }
        return true;
    }

    // Whether every value of the type equals itself: nothing it holds is a float, whose NaN
    // doesn't, or has an `Equal` of its own, which needn't.
    bool self_equal(const Type* t, std::unordered_set<const Type*>& seen) const {
        if (is_float(t) || is_simd_float(t) || hand(t, prop_equal)) return false;
        if (!seen.insert(t).second) return true;
        for (const Type* x : held(t)) {
            if (!self_equal(x, seen)) return false;
        }
        return true;
    }

    std::string cmp_fn(const Type* t) const {
        (void)ctype(t);
        if (uses_) uses_->add_cmp(t);
        return "cx_cmp_" + part(t);
    }

    // `xs.sort()` on the list `l` points to. The runtime sorts integers, `char`, `rune` and `bool`,
    // and an enum whose values go up as it declares them is sorted as its values; for anything
    // else the file has a sort of its own, from `calx_sort.h`. A stable one takes `at`, the sort's
    // place, for the panic when a hand-written `Order` contradicts itself.
    // Sorting the `len` elements of type `t` from `ptr`, a list's or an array's.
    std::string sort_call(const Type* t, const std::string& ptr, const std::string& len, const std::string& at) const {
        const Type* key = t->kind == TypeKind::enum_ && !t->has_data && tags_in_order(t) && !hand(t, prop_order) ? t->repr : t;
        switch (key->kind) {
            case TypeKind::int_: case TypeKind::char_: case TypeKind::rune: case TypeKind::bool_:
                return "cx_sort_" + helper(key) + "((" + ctype(key) + "*)" + ptr + ", " + len + ")";
            default: break;
        }
        (void)ctype(t);
        if (uses_) uses_->add_sort(t);
        std::unordered_set<const Type*> seen;
        std::string where = exact_order(t, seen) ? "" : ", " + at;
        return "cx_sort_" + part(t) + "(" + ptr + ", " + len + where + ")";
    }

    // -1, 0 or 1, as `a` is less than, equal to or greater than `b`, both places of type `t`.
    std::string compare(const Type* t, const std::string& a, const std::string& b) {
        if (t->kind == TypeKind::str) return "cx_str_cmp(" + a + ", " + b + ")";
        if (t->kind == TypeKind::string) return "cx_str_cmp(cx_sv(" + a + "), cx_sv(" + b + "))";
        if (has_cmp_glue(t)) return cmp_fn(t) + "(" + a + ", " + b + ")";
        if (t->kind == TypeKind::handle) {
            std::string x = "cx_handle_key(" + a + ")", y = "cx_handle_key(" + b + ")";
            return "((" + x + " > " + y + ") - (" + x + " < " + y + "))";
        }
        return "((" + a + " > " + b + ") - (" + a + " < " + b + "))";
    }

    // Whether `<` on the type is one comparison in C.
    bool scalar_order(const Type* t) const {
        if (hand(t, prop_order)) return false;
        switch (t->kind) {
            case TypeKind::int_: case TypeKind::char_: case TypeKind::rune: case TypeKind::bool_: return true;
            case TypeKind::enum_: return !t->has_data && tags_in_order(t);
            default: return false;
        }
    }

    // The members of a struct or tuple, in the order they're compared.
    Parts ordered_parts(const Type* t) const {
        Parts parts;
        if (t->kind == TypeKind::struct_) {
            for (std::uint32_t i = 0; i < t->item->fields.size(); i++) {
                if (is_panic_type(t) && i == prog_.panic_raw_field) continue;
                parts.push_back({member(t, i), t->item->fields[i].resolved});
            }
        } else {
            for (std::uint32_t i = 0; i < t->elems.size(); i++) parts.push_back({member(t, i), t->elems[i]});
        }
        return parts;
    }

    // Whether `a` comes before `b`, both places: what sorting asks. A struct or tuple of scalars
    // compares every member and combines the results with `&` and `|`, so there's no branch to
    // mispredict: `a.x < b.x | (a.x == b.x & a.y < b.y)`.
    std::string less(const Type* t, const std::string& a, const std::string& b) {
        if ((t->kind == TypeKind::struct_ || t->kind == TypeKind::tuple) && !hand(t, prop_order)) {
            Parts parts = ordered_parts(t);
            bool scalars = !parts.empty() && parts.size() <= 8;
            for (const auto& [m, x] : parts) scalars = scalars && scalar_order(x);
            if (scalars) {
                std::string s;
                for (std::size_t k = parts.size(); k-- > 0;) {
                    std::string x = a + parts[k].first, y = b + parts[k].first;
                    s = s.empty() ? "(" + x + " < " + y + ")" : "((" + x + " < " + y + ") | ((" + x + " == " + y + ") & " + s + "))";
                }
                return s;
            }
        }
        if (t->kind == TypeKind::str || t->kind == TypeKind::string || has_cmp_glue(t)) return "(" + compare(t, a, b) + " < 0)";
        if (t->kind == TypeKind::handle) return "(cx_handle_key(" + a + ") < cx_handle_key(" + b + "))";
        return "(" + a + " < " + b + ")";
    }

    // The derived `Order` of a struct or tuple of integers, runes, bools and plain enums, as one
    // compare of numbers: the members' bits side by side in a 64- or 128-bit number, the first
    // member's highest, so the first difference decides. Each signed member's sign bit is flipped
    // so it orders as unsigned does, except the first's, which the compare treats as signed. It's
    // one compare and a subtract with borrow, where `less` is a compare a member that clang may
    // split into branches. Empty if the members take more than 128 bits, or there's only one.
    std::string packed_less(const Type* t, const std::string& a, const std::string& b) const {
        if ((t->kind != TypeKind::struct_ && t->kind != TypeKind::tuple) || hand(t, prop_order)) return "";
        Parts parts = ordered_parts(t);
        if (parts.size() < 2) return "";
        std::vector<std::pair<unsigned, bool>> widths;  // bits, and whether signed
        unsigned total = 0;
        for (const auto& [m, x] : parts) {
            std::pair<unsigned, bool> w;
            switch (x->kind) {
                case TypeKind::int_: w = {static_cast<unsigned>(bits_of(x)), x->is_signed}; break;
                case TypeKind::char_: w = {16, false}; break;
                case TypeKind::rune: w = {32, false}; break;
                case TypeKind::bool_: w = {1, false}; break;
                case TypeKind::enum_:
                    if (x->has_data || !tags_in_order(x)) return "";
                    w = {x->repr->bits, x->repr->is_signed};
                    break;
                default: return "";
            }
            total += w.first;
            widths.push_back(w);
        }
        if (total > 128) return "";
        unsigned size = total <= 64 ? 64 : 128;
        std::string wide = size == 64 ? "cx_u64" : "unsigned __int128";
        auto key = [&](const std::string& v) {
            std::string s;
            unsigned low = size;
            for (std::size_t i = 0; i < parts.size(); i++) {
                auto [bits, sign] = widths[i];
                low -= bits;
                std::string x = v + parts[i].first;
                if (bits > 1) {
                    std::string u = "cx_u" + std::to_string(bits);
                    x = "(" + u + ")(" + x + ")";
                    if (sign && i > 0) x = "(" + u + ")(" + x + " ^ (" + u + ")(1ull << " + std::to_string(bits - 1) + "))";
                }
                x = "(" + wide + ")" + x;
                if (low) x = "(" + x + " << " + std::to_string(low) + ")";
                s += (s.empty() ? "" : " | ") + x;
            }
            return "(" + s + ")";
        };
        if (widths[0].second) {
            std::string sw = size == 64 ? "cx_i64" : "__int128";
            return "((" + sw + ")" + key(a) + " < (" + sw + ")" + key(b) + ")";
        }
        return "(" + key(a) + " < " + key(b) + ")";
    }

    // The derived `Order`: what two values hold, compared in turn until one differs. A list that
    // runs out first is less, `none` is less than `some`, and an enum's variants come in the order
    // they're declared.
    std::string cmp_body(const Type* t) {
        // `Ordering`'s variants are -1, 0 and 1, plus one.
        if (Item* h = hand(t, prop_order)) return "    return (int)" + call_hand(h, {"a", "b"}) + " - 1;\n";
        auto all = [&](const Parts& parts) {
            std::string s;
            for (const auto& [m, x] : parts) {
                s += "    { int c = " + compare(x, "a" + m, "b" + m) + "; if (c) return c; }\n";
            }
            return s + "    return 0;\n";
        };
        switch (t->kind) {
            case TypeKind::struct_: {
                if (is_panic_type(t)) {
                    std::string s;
                    for (std::uint32_t i = 0; i < t->item->fields.size(); i++) {
                        if (i == prog_.panic_raw_field) continue;
                        std::string ma = i == prog_.panic_trace_field
                                             ? "(*cx_panic_trace_read(&a.trace, a.raw_trace))"
                                             : "a" + member(t, i);
                        std::string mb = i == prog_.panic_trace_field
                                             ? "(*cx_panic_trace_read(&b.trace, b.raw_trace))"
                                             : "b" + member(t, i);
                        s += "    { int c = " + compare(t->item->fields[i].resolved, ma, mb) + "; if (c) return c; }\n";
                    }
                    return s + "    return 0;\n";
                }
                Parts parts;
                for (std::uint32_t i = 0; i < t->item->fields.size(); i++) parts.push_back({member(t, i), t->item->fields[i].resolved});
                return all(parts);
            }
            case TypeKind::tuple: {
                Parts parts;
                for (std::uint32_t i = 0; i < t->elems.size(); i++) parts.push_back({member(t, i), t->elems[i]});
                return all(parts);
            }
            case TypeKind::optional:
                if (is_niche_opt(t)) {
                    return "    if ((a.v.ptr != 0) != (b.v.ptr != 0)) return a.v.ptr ? 1 : -1;\n    if (!a.v.ptr) return 0;\n    return " +
                           compare(t->elem, "a.v", "b.v") + ";\n";
                }
                return "    if (a.has != b.has) return a.has ? 1 : -1;\n    if (!a.has) return 0;\n    return " +
                       compare(t->elem, "a.v", "b.v") + ";\n";
            case TypeKind::array:
                return "    for (cx_usize i = 0; i < " + std::to_string(t->length) + "; i++) {\n        int c = " +
                       compare(t->elem, "a.v[i]", "b.v[i]") + ";\n        if (c) return c;\n    }\n    return 0;\n";
            case TypeKind::list:
                if (is_single_ptr_box(t)) {
                    return "    if (a.ptr == b.ptr) return 0;\n    if (!a.ptr) return -1;\n    if (!b.ptr) return 1;\n    return " +
                           compare(t->elem, "a.ptr[0]", "b.ptr[0]") + ";\n";
                }
                return "    cx_usize n = a.len < b.len ? a.len : b.len;\n    for (cx_usize i = 0; i < n; i++) {\n        int c = " +
                       compare(t->elem, "a.ptr[i]", "b.ptr[i]") +
                       ";\n        if (c) return c;\n    }\n    return (a.len > b.len) - (a.len < b.len);\n";
            default: {
                const Slice<VariantDecl>& vs = t->item->variants;
                if (!t->has_data) {
                    // Values that don't go up in declaration order: compare the positions.
                    std::string s = "    int x = 0, y = 0;\n";
                    for (const char* side : {"a", "b"}) {
                        s += std::string("    switch (") + side + ") {\n";
                        for (std::uint32_t i = 0; i < vs.size(); i++) {
                            s += "    case " + int_const(t->repr, vs[i].tag) + ": " + (side[0] == 'a' ? "x" : "y") + " = " +
                                 std::to_string(i) + "; break;\n";
                        }
                        s += "    default: break;\n    }\n";
                    }
                    return s + "    return (x > y) - (x < y);\n";
                }
                // An enum with data has its variants' positions as its tags.
                std::string s = "    if (a.tag != b.tag) return a.tag < b.tag ? -1 : 1;\n    switch (a.tag) {\n";
                for (std::uint32_t i = 0; i < vs.size(); i++) {
                    if (vs[i].types.empty()) continue;
                    s += "    case " + int_const(t->repr, vs[i].tag) + ": {\n";
                    for (std::size_t k = 0; k < vs[i].types.size(); k++) {
                        std::string f = ".u.v" + std::to_string(i) + "." + variant_field(t, i, k);
                        s += "        { int c = " + compare(vs[i].types[k], "a" + f, "b" + f) + "; if (c) return c; }\n";
                    }
                    s += "        return 0;\n    }\n";
                }
                return s + "    default: return 0;\n    }\n";
            }
        }
    }

    // A file's own instance of the sort, for a type the runtime doesn't sort.
    std::string sort_bodies(const Type* t) {
        std::unordered_set<const Type*> seen;
        std::string stable = exact_order(t, seen) ? "" : "#define CX_SORT_STABLE\n";
        return stable + "#define CX_SORT_T " + ctype(t) + "\n#define CX_SORT_NAME cx_sort_" + part(t) +
               "\n#define CX_SORT_LESS(cx_sa, cx_sb) " + less(t, "(*cx_sa)", "(*cx_sb)") +
               "\n#define CX_SORT_STATIC\n" + no_debug("#include \"calx_sort.h\"\n");
    }

    // --- maps and sets (D94) -------------------------------------------------------------------

    static bool is_table(const Type* t) { return t->kind == TypeKind::map || t->kind == TypeKind::set; }

    // `body`, whose lines are already indented one step past `indent`, run for each slot `i` of
    // the table `tab` (`m->` or `v.`) that holds a value: a group of 16 control bytes at a time,
    // so finding the full slots takes no branch per slot.
    static std::string each_full(const std::string& tab, const std::string& indent, const std::string& body) {
        std::string s = indent + "for (cx_usize g = 0; g <= " + tab + "mask; g += CX_GROUP) {\n" + indent +
                        "    for (cx_u32 bits = cx_group_full(" + tab + "ctrl + g); bits; bits &= bits - 1) {\n" + indent +
                        "        cx_usize i = g + (cx_usize)__builtin_ctz(bits);\n";
        for (std::size_t at = 0; at < body.size();) {
            std::size_t end = body.find('\n', at);
            s += "    " + body.substr(at, end - at + 1);
            at = end + 1;
        }
        return s + indent + "    }\n" + indent + "}\n";
    }
    // `body` for each slot `i` of the table `tab` that holds a value. A Java table goes bin by bin,
    // in Java's order (D105).
    // Each node of a Java table in the order a loop goes: along the order its keys went in where
    // it's kept, else as `each_slot` does. Freeing, copying and comparing don't need the order.
    static std::string each_java_ordered(const Type* t, const std::string& tab, const std::string& indent, const std::string& body) {
        std::string s = indent + "if (" + tab + "order) {\n" + indent + "    for (cx_i32 o = 0; o < " + tab + "order[0]; o++) {\n" + indent +
                        "        cx_i32 i = " + tab + "order[2 + o];\n";
        for (std::size_t at = 0; at < body.size();) {
            std::size_t end = body.find('\n', at);
            s += "    " + body.substr(at, end - at + 1);
            at = end + 1;
        }
        s += indent + "    }\n" + indent + "} else {\n";
        std::string bins = each_slot(t, tab, indent + "    ", body);
        return s + bins + indent + "}\n";
    }

    static std::string each_slot(const Type* t, const std::string& tab, const std::string& indent, const std::string& body) {
        if (t->table == TableKind::linked) {
            // Along the list, in the order the keys went in (D109). An empty table has no list.
            std::string s = indent + "if (" + tab + "mask) {\n" + indent + "    const cx_u32* link = " + links(tab) + ";\n" + indent +
                            "    for (cx_usize i = (cx_usize)link[1] - 1; i != CX_NOT_FOUND; i = (cx_usize)link[2 * i + 3] - 1) {\n";
            for (std::size_t at = 0; at < body.size();) {
                std::size_t end = body.find('\n', at);
                s += "    " + body.substr(at, end - at + 1);
                at = end + 1;
            }
            return s + indent + "    }\n" + indent + "}\n";
        }
        if (t->table == TableKind::fastutil) {
            // fastutil's order: the key 0 first, in slot `n`, then the last slot to the first (D107).
            std::string s = int_keys(t) ? indent + "for (cx_u32 i = " + tab + "slots ? " + tab + "n + 1 : 0; i-- > 0;) {\n" + indent +
                                              "    if (i == " + tab + "n ? !" + tab + "zero : " + slot_key(t, tab + "slots[i]") +
                                              " == 0) continue;\n"
                                        : indent + "for (cx_u32 i = " + tab + "slots ? " + tab + "n : 0; i-- > 0;) {\n" + indent +
                                              "    if (!" + tab + "hash[i]) continue;\n";
            return s + body + indent + "}\n";
        }
        if (t->table != TableKind::java) return each_full(tab, indent, body);
        std::string s = indent + "for (cx_u32 bin = 0; bin < " + tab + "cap; bin++) {\n" + indent + "    for (cx_i32 i = cx_jt_first(" +
                        tab + "heads[bin]); i >= 0; i = " + tab + "nodes[i].next) {\n";
        for (std::size_t at = 0; at < body.size();) {
            std::size_t end = body.find('\n', at);
            s += "    " + body.substr(at, end - at + 1);
            at = end + 1;
        }
        return s + indent + "    }\n" + indent + "}\n";
    }
    // Like `each_slot`, when visit order does not matter (drop, copy, clear, equality): for Java
    // tables with no removed-node holes (`!spare`), walk the dense `nodes[0..used)` array linearly
    // instead of scanning all `cap` buckets and chasing bin links.
    static std::string each_slot_unordered(const Type* t, const std::string& tab, const std::string& indent, const std::string& body) {
        if (t->table != TableKind::java) return each_slot(t, tab, indent, body);
        auto indent_body = [&](const std::string& extra) {
            std::string out;
            for (std::size_t at = 0; at < body.size();) {
                std::size_t end = body.find('\n', at);
                out += extra + body.substr(at, end - at + 1);
                at = end + 1;
            }
            return out;
        };
        return indent + "if (" + tab + "len) {\n" +
               indent + "    if (__builtin_expect(!" + tab + "spare, 1)) {\n" +
               indent + "        for (cx_u32 i = 0; i < " + tab + "used; i++) {\n" +
               indent_body("        ") +
               indent + "        }\n" +
               indent + "    } else {\n" +
               indent + "        for (cx_u32 bin = 0; bin < " + tab + "cap; bin++) {\n" +
               indent + "            for (cx_i32 i = cx_jt_first(" + tab + "heads[bin]); i >= 0; i = " + tab + "nodes[i].next) {\n" +
               indent_body("            ") +
               indent + "            }\n" +
               indent + "        }\n" +
               indent + "    }\n" +
               indent + "}\n";
    }
    // The value in a map's slot `slot`, which holds its key and value (CLX-71). A sorted table's
    // loop gives the value already.
    static std::string map_value_at(const Type* t, const std::string& slot) {
        return t->table == TableKind::sorted ? slot : slot + ".f1";
    }
    // What slot `i` of the table `tab` holds.
    std::string slot_at(const Type* t, const std::string& tab, const std::string& i) {
        if (t->table == TableKind::java) return tab + "nodes[" + i + "].v";
        if (t->table == TableKind::fastutil) return tab + "slots[" + i + "]";
        return own_slot(t, tab, i);
    }
    // Slot `i` of a `Map`'s, a `Set`'s or a linked table's `tab` (`m->` or `v.`), whose slots end
    // where its control bytes start (CLX-234).
    std::string own_slot(const Type* t, const std::string& tab, const std::string& i) {
        return "CX_SLOT(" + slot_ctype(t) + ", " + tab + "ctrl, " + tab + "mask, " + i + ")";
    }
    // A linked table's list, after its control bytes (D109).
    static std::string links(const std::string& tab) { return "cx_lk_links(" + tab + "ctrl, " + tab + "mask)"; }
    // What a table of `buckets` slots keeps after its control bytes: a linked table's list.
    static std::string table_extra(const Type* t, const std::string& buckets) {
        return t->table == TableKind::linked ? "cx_lk_bytes(" + buckets + ")" : "0";
    }
    // The start of a table's C name: `cx_map_`, `cx_jmap_` and the rest.
    static std::string table_prefix(const Type* t) {
        switch (t->table) {
            case TableKind::java: return "cx_j";
            case TableKind::fastutil: return "cx_o";
            case TableKind::linked: return "cx_l";
            case TableKind::sorted: return "cx_s";
            default: return "cx_";
        }
    }
    // Whether a table is Calx's own, which hashes its keys with `Hash`: a `Map` or a `Set`, or a
    // linked one (D109).
    static bool own_table(const Type* t) { return is_table(t) && (t->table == TableKind::native || t->table == TableKind::linked); }
    // A Java table's node: a hash, the next node in its bin, and a slot.
    std::string jnode(const Type* t) const { return ctype(t) + "_node"; }
    // What a table's keys are: a map's keys, or a set's values.
    static Type* table_key(const Type* t) { return t->kind == TypeKind::map ? t->key : t->elem; }
    // Whether a fastutil table's keys are integers, which it keeps as fastutil's `Int2...` and
    // `Long2...` tables do, with 0 marking an empty slot (D107).
    static bool int_keys(const Type* t) {
        const Type* k = table_key(t);
        return k->kind == TypeKind::int_ || k->kind == TypeKind::char_ || k->kind == TypeKind::rune;
    }
    // What a slot holds: a map's `(K, V)`, or a set's value.
    static Type* slot_type(const Type* t) { return t->kind == TypeKind::map ? t->entry : t->elem; }

    // A `Map` or `Set` of Calx's own, or a linked one, keyed by `String` keeps each key as a
    // `cx_skey`, 16 bytes that hold a short key's text in place (CLX-316). A set's slot is the key,
    // and a map's a struct of the key and the value, `.f0` and `.f1`, as the entry's are.
    static bool skey(const Type* t) { return own_table(t) && str_key(t); }
    std::string slot_ctype(const Type* t) {
        if (!skey(t)) return ctype(slot_type(t));
        return t->kind == TypeKind::map ? ctype(t) + "_kv" : std::string("cx_skey");
    }
    // Whether a slot owns nothing, so it's copied and dropped as bytes.
    bool slot_plain(const Type* t) { return !skey(t) && is_copy(slot_type(t)); }
    // Dropping the slot at `at`, and a copy of the one at `from`.
    std::string drop_slot(const Type* t, const std::string& at) {
        if (!skey(t)) return drop_fn(slot_type(t)) + "(&" + at + ");";
        if (t->kind == TypeKind::set) return "cx_drop_skey(&" + at + ");";
        std::string s = "cx_drop_skey(&" + at + ".f0);";
        if (!is_copy(t->elem)) s += " " + drop_fn(t->elem) + "(&" + at + ".f1);";
        return s;
    }
    std::string copy_slot(const Type* t, const std::string& from) {
        if (!skey(t)) return copy_fn(slot_type(t)) + "(&" + from + ")";
        if (t->kind == TypeKind::set) return "cx_copy_skey(&" + from + ")";
        std::string v = is_copy(t->elem) ? from + ".f1" : copy_fn(t->elem) + "(&" + from + ".f1)";
        return "((" + slot_ctype(t) + "){ .f0 = cx_copy_skey(&" + from + ".f0), .f1 = " + v + " })";
    }
    // A slot's key `k`, from `slot_key`, as a lookup has it, its hash, and as a `String`: a view
    // for a String key.
    std::string key_lookup(const Type* t, const std::string& k) { return skey(t) ? "cx_skey_str(&" + k + ")" : as_lookup(t, k); }
    std::string key_hash(const Type* t, const std::string& k) {
        return skey(t) ? "cx_hash_str(cx_skey_str(&" + k + "))" : hash_value(table_key(t), k);
    }
    static std::string key_value(const Type* t, const std::string& k) { return skey(t) ? "cx_skey_view(&" + k + ")" : k; }
    // What a loop sees in the slot `s`: a map's entry, with a view of a String key.
    std::string slot_value(const Type* t, const std::string& s) {
        if (!skey(t)) return s;
        if (t->kind == TypeKind::set) return key_value(t, s);
        return "((" + ctype(t->entry) + "){ .f0 = " + key_value(t, s + ".f0") + ", .f1 = " + s + ".f1 })";
    }
    // The key in the slot `s`.
    static std::string slot_key(const Type* t, const std::string& s) { return t->kind == TypeKind::map ? s + ".f0" : s; }
    // A `String` key is looked up as a `cx_str`, so a lookup never makes a `String`.
    static bool str_key(const Type* t) { return table_key(t)->kind == TypeKind::string; }
    std::string lookup_ctype(const Type* t) { return str_key(t) ? "cx_str" : ctype(table_key(t)); }
    static std::string as_lookup(const Type* t, const std::string& k) { return str_key(t) ? "cx_sv(" + k + ")" : k; }
    static bool const_string_lit(const Expr* e, std::string& out, int depth = 0) {
        if (!e || depth > 8) return false;
        if (e->kind == ExprKind::string_lit && e->parts->interpolations.empty()) {
            out = literal_text(e);
            return true;
        }
        if (e->kind == ExprKind::name && e->ref == Ref::const_ && e->item && e->item->value) {
            return const_string_lit(e->item->value, out, depth + 1);
        }
        return false;
    }
    static std::int32_t const_java_hash(std::string_view s) {
        std::uint32_t h = 0;
        const auto* p = reinterpret_cast<const std::uint8_t*>(s.data());
        std::size_t n = s.size(), i = 0;
        while (i < n) {
            std::uint8_t b = p[i];
            if (b < 0x80) {
                h = h * 31u + b;
                i++;
                continue;
            }
            std::uint32_t r = 0;
            if (b < 0xE0 && i + 1 < n) {
                r = ((std::uint32_t)(b & 0x1Fu) << 6) | (p[i + 1] & 0x3Fu);
                i += 2;
            } else if (b < 0xF0 && i + 2 < n) {
                r = ((std::uint32_t)(b & 0x0Fu) << 12) | ((std::uint32_t)(p[i + 1] & 0x3Fu) << 6) | (p[i + 2] & 0x3Fu);
                i += 3;
            } else if (i + 3 < n) {
                r = ((std::uint32_t)(b & 0x07u) << 18) | ((std::uint32_t)(p[i + 1] & 0x3Fu) << 12) |
                    ((std::uint32_t)(p[i + 2] & 0x3Fu) << 6) | (p[i + 3] & 0x3Fu);
                i += 4;
            } else {
                r = b;
                i++;
            }
            if (r < 0x10000u) {
                h = h * 31u + r;
            } else {
                r -= 0x10000u;
                h = h * 31u + (0xD800u | (r >> 10));
                h = h * 31u + (0xDC00u | (r & 0x3FFu));
            }
        }
        return static_cast<std::int32_t>(h);
    }
    static std::uint64_t const_hash_mix(std::uint64_t a, std::uint64_t b) {
        std::uint64_t a0 = a & 0xFFFFFFFFull, a1 = a >> 32;
        std::uint64_t b0 = b & 0xFFFFFFFFull, b1 = b >> 32;
        std::uint64_t p00 = a0 * b0, p01 = a0 * b1, p10 = a1 * b0, p11 = a1 * b1;
        std::uint64_t mid = (p00 >> 32) + (p01 & 0xFFFFFFFFull) + (p10 & 0xFFFFFFFFull);
        std::uint64_t lo = (p00 & 0xFFFFFFFFull) | (mid << 32);
        std::uint64_t hi = p11 + (p01 >> 32) + (p10 >> 32) + (mid >> 32);
        return lo ^ hi;
    }
    static std::uint64_t const_hash_bytes(std::string_view s) {
        const auto* p = reinterpret_cast<const std::uint8_t*>(s.data());
        std::size_t n = s.size();
        auto rd32 = [](const std::uint8_t* q) -> std::uint32_t {
            return (std::uint32_t)q[0] | ((std::uint32_t)q[1] << 8) | ((std::uint32_t)q[2] << 16) | ((std::uint32_t)q[3] << 24);
        };
        auto rd64 = [&](const std::uint8_t* q) -> std::uint64_t {
            return (std::uint64_t)rd32(q) | ((std::uint64_t)rd32(q + 4) << 32);
        };
        std::uint64_t h = 0x243F6A8885A308D3ull ^ ((std::uint64_t)n * 0x9E3779B97F4A7C15ull);
        std::uint64_t a, b;
        if (n <= 16) {
            if (n >= 8) {
                a = rd64(p);
                b = rd64(p + n - 8);
            } else if (n >= 4) {
                a = rd32(p);
                b = rd32(p + n - 4);
            } else if (n > 0) {
                a = ((std::uint64_t)p[0] << 16) | ((std::uint64_t)p[n >> 1] << 8) | p[n - 1];
                b = 0;
            } else {
                a = b = 0;
            }
        } else {
            while (n > 16) {
                h = const_hash_mix(rd64(p) ^ 0xA0761D6478BD642Full, rd64(p + 8) ^ h);
                p += 16;
                n -= 16;
            }
            a = rd64(p + n - 16);
            b = rd64(p + n - 8);
        }
        return const_hash_mix(a ^ 0xE7037ED1A0B428DBull, b ^ h);
    }
    std::string lookup_hash(const Type* t, const std::string& k, const Expr* key_expr = nullptr) {
        std::string lit;
        if (key_expr && str_key(t) && const_string_lit(key_expr, lit)) {
            if (t->table == TableKind::java) {
                std::uint32_t h = static_cast<std::uint32_t>(const_java_hash(lit));
                std::int32_t spread = static_cast<std::int32_t>(h ^ (h >> 16));
                return "((cx_i32)" + std::to_string(spread) + ")";
            }
            if (t->table == TableKind::fastutil) {
                std::uint32_t h = static_cast<std::uint32_t>(const_java_hash(lit)) * 0x9E3779B9u;
                std::uint32_t mixed = h ^ (h >> 16);
                return "((cx_u32)" + std::to_string(mixed) + "u)";
            }
            return "((cx_u64)" + std::to_string(const_hash_bytes(lit)) + "ULL)";
        }
        if (t->table == TableKind::fastutil) return open_hash(t, k, true);
        if (t->table == TableKind::java) return "cx_jt_spread(" + (str_key(t) ? "cx_str_java_hash_fast(" + k + ")" : java_hash_of(table_key(t), k)) + ")";
        return str_key(t) ? "cx_hash_str(" + k + ")" : hash_value(table_key(t), k);
    }
    // The hash fastutil places a key by (D107): `mix` of an integer key itself, as its `Int2...`
    // and `Long2...` tables have it, and of `hashCode` for the rest, as its `Object2...` tables
    // have it. With `lookup`, `k` is what a lookup has: a `String` key's is a `str`.
    std::string open_hash(const Type* t, const std::string& k, bool lookup) {
        const Type* key = table_key(t);
        if (int_keys(t)) return key->kind == TypeKind::int_ && bits_of(key) == 64 ? "cx_oh_mix64((cx_u64)(" + k + "))" : "cx_oh_mix32((cx_i32)(" + k + "))";
        return "cx_oh_mix32(" + (lookup && str_key(t) ? "cx_str_java_hash_fast(" + k + ")" : java_hash_of(key, k)) + ")";
    }
    // The order a Java table's tree bins sort by: its keys' `Order`, or none (D105).
    std::string java_order(const Type* t) { return prog_.java_ordered.count(table_key(t)) ? table_fn("jorder", t) : "0"; }

    // Java's `hashCode` of the value `v`, a place, of type `t` (D105): what a struct or an enum
    // writes, and Java's own for the rest, as `Integer`, `Long`, `Boolean`, `Character`,
    // `String`, `List`, `Float` and `Double` have it.
    std::string java_hash_of(const Type* t, const std::string& v) {
        if (Item* h = hand(t, prop_java_hash)) {
            if (uses_) uses_->add_fn(h);
            return call_hand(h, {v.c_str()});
        }
        switch (t->kind) {
            case TypeKind::bool_: return "((" + v + ") ? 1231 : 1237)";
            case TypeKind::int_:
                if (bits_of(t) == 64) return "cx_java_long_hash((cx_u64)(" + v + "))";
                return "((cx_i32)(" + v + "))";
            case TypeKind::char_: case TypeKind::rune: return "((cx_i32)(" + v + "))";
            case TypeKind::float_: return std::string(t->bits == 32 ? "cx_java_float_hash(" : "cx_java_double_hash(") + v + ")";
            case TypeKind::str: return "cx_str_java_hash_fast(" + v + ")";
            case TypeKind::string: return "cx_str_java_hash_fast(cx_sv(" + v + "))";
            case TypeKind::list: {
                // `31 * h` plus each element's, from 1.
                std::string l = tmp(), h = tmp(), i = tmp();
                return "({ const " + ctype(t) + "* " + l + " = &" + v + "; cx_i32 " + h + " = 1; for (cx_usize " + i + " = 0; " + i +
                       " < " + l + "->len; " + i + "++) " + h + " = 31 * " + h + " + " + java_hash_of(t->elem, l + "->ptr[" + i + "]") +
                       "; " + h + "; })";
            }
            default: return "0";
        }
    }
    // A key argument, as `lookup_ctype` has it: a `String` key's can be a `str` or a `String`.
    std::string lookup_value(Expr* a, const Type* t) {
        if (str_key(t)) return text_view(a);
        return value(a, table_key(t));
    }
    std::string table_fn(const char* what, const Type* t) const {
        (void)ctype(t);
        if (uses_) uses_->add_table(t);
        return std::string("cx_") + what + "_" + part(t);
    }
    std::string hash_fn(const Type* t) const {
        (void)ctype(t);
        if (uses_) uses_->add_hash(t);
        return "cx_hash_" + part(t);
    }

    // The hash of the value `v` of type `t`: equal values hash the same.
    std::string hash_value(const Type* t, const std::string& v) {
        if (t->kind == TypeKind::str) return "cx_hash_str(" + v + ")";
        if (t->kind == TypeKind::string) return "cx_hash_str(cx_sv(" + v + "))";
        if (hash_glue(t)) return hash_fn(t) + "(" + v + ")";
        return "cx_hash_word(CX_HASH_SEED, " + hash_word(t, v) + ")";
    }
    // What a value adds to the hash of what holds it: a number, or what's stored as one, as
    // itself, and anything else as its own hash.
    std::string hash_word(const Type* t, const std::string& v) {
        if (t->kind == TypeKind::str || t->kind == TypeKind::string || hash_glue(t)) return hash_value(t, v);
        if (is_int(t) && t->is_signed) return "(cx_u64)(cx_i64)(" + v + ")";
        if (t->kind == TypeKind::handle) return "cx_handle_key(" + v + ")";
        return "(cx_u64)(" + v + ")";
    }

    // Everything a value holds, in order, folded into the hash. An enum's variant, an optional's
    // flag and a list's length go in first, so `[1], [2]` and `[1, 2]` differ.
    std::string hash_body(const Type* t) {
        if (Item* f = hand(t, prop_hash)) {
            const Type* ht = prog_.hasher;
            return "    " + ctype(ht) + " h = {0};\n    h" + member(ht, 0) + " = CX_HASH_SEED;\n    " + call_hand(f, {"v", "h"}) +
                   ";\n    return h" + member(ht, 0) + ";\n";
        }
        std::string s = "    cx_u64 h = CX_HASH_SEED;\n";
        auto add = [&](const Type* x, const std::string& v, const std::string& indent) {
            return indent + "h = cx_hash_word(h, " + hash_word(x, v) + ");\n";
        };
        switch (t->kind) {
            case TypeKind::struct_:
                for (std::uint32_t i = 0; i < t->item->fields.size(); i++) {
                    if (is_panic_type(t)) {
                        if (i == prog_.panic_raw_field) continue;
                        if (i == prog_.panic_trace_field) {
                            s += add(t->item->fields[i].resolved, "(*cx_panic_trace_read(&v.trace, v.raw_trace))", "    ");
                            continue;
                        }
                    }
                    s += add(t->item->fields[i].resolved, "v" + member(t, i), "    ");
                }
                break;
            case TypeKind::tuple:
                for (std::uint32_t i = 0; i < t->elems.size(); i++) s += add(t->elems[i], "v" + member(t, i), "    ");
                break;
            case TypeKind::optional:
                if (is_niche_opt(t)) {
                    s += "    h = cx_hash_word(h, v.v.ptr != 0);\n    if (v.v.ptr) " + add(t->elem, "v.v", "").substr(0);
                } else {
                    s += "    h = cx_hash_word(h, v.has);\n    if (v.has) " + add(t->elem, "v.v", "").substr(0);
                }
                break;
            case TypeKind::array:
                s += "    for (cx_usize i = 0; i < " + std::to_string(t->length) + "; i++) " + add(t->elem, "v.v[i]", "");
                break;
            case TypeKind::list:
                if (is_single_ptr_box(t)) {
                    s += "    if (v.ptr) " + add(t->elem, "v.ptr[0]", "");
                    break;
                }
                s += "    h = cx_hash_word(h, v.len);\n    for (cx_usize i = 0; i < v.len; i++) " + add(t->elem, "v.ptr[i]", "");
                break;
            case TypeKind::deque:
                s += "    h = cx_hash_word(h, v.len);\n    for (cx_usize i = 0, j = v.head; i < v.len; i++, j = j + 1 == v.cap ? 0 : j + 1) " +
                     add(t->elem, "v.ptr[j]", "");
                break;
            default: {
                s += "    h = cx_hash_word(h, (cx_u64)v.tag);\n    switch (v.tag) {\n";
                const Slice<VariantDecl>& vs = t->item->variants;
                for (std::uint32_t i = 0; i < vs.size(); i++) {
                    if (vs[i].types.empty()) continue;
                    s += "    case " + int_const(t->repr, vs[i].tag) + ":\n";
                    for (std::size_t k = 0; k < vs[i].types.size(); k++) {
                        s += add(vs[i].types[k], "v.u.v" + std::to_string(i) + "." + variant_field(t, i, k), "        ");
                    }
                    s += "        break;\n";
                }
                s += "    default: break;\n    }\n";
                break;
            }
        }
        return s + "    return h;\n";
    }

    // `$name` in `text` replaced by its value.
    static std::string fill(std::string text, const std::vector<std::pair<std::string, std::string>>& with) {
        for (const auto& [k, v] : with) {
            for (std::size_t at = text.find(k); at != std::string::npos; at = text.find(k, at + v.size())) {
                text.replace(at, k.size(), v);
            }
        }
        return text;
    }

    std::vector<std::pair<std::string, std::string>> table_names(const Type* t) {
        bool map = t->kind == TypeKind::map;
        return {
            {"$find", table_fn("find", t)}, {"$grow", table_fn("grow", t)}, {"$putend", table_fn("putend", t)}, {"$put", table_fn("put", t)},
            {"$clear", table_fn("clear", t)}, {"$reserve", table_fn("reserve", t)}, {"$T", ctype(t)},
            {"$S", slot_ctype(t)}, {"$KL", lookup_ctype(t)}, {"$K", ctype(table_key(t))},
            {"$V", map ? ctype(t->elem) : std::string()},
        };
    }

    // --- priority queues (D113) -----------------------------------------------------------------

    // A queue's functions, from the template `calx_heap.h`. Elements that compare as one number
    // go down two levels a step.
    std::string heap_decls(const Type* t) {
        const Type* el = t->elem;
        std::string packed = packed_less(el, "(cx_ha)", "(cx_hb)");
        std::string s = "#define CX_HP_T " + ctype(t) + "\n#define CX_HP_NAME " + ctype(t) + "\n#define CX_HP_E " + ctype(el) +
                        "\n#define CX_HP_LESS(cx_ha, cx_hb) " + (packed.empty() ? less(el, "(cx_ha)", "(cx_hb)") : packed) + "\n";
        if (!is_copy(el)) s += "#define CX_HP_DROP(cx_p) " + drop_fn(el) + "(cx_p)\n";
        if (scalar_order(el) || !packed.empty()) s += "#define CX_HP_CHEAP\n";
        return s + no_debug("#include \"calx_heap.h\"\n");
    }

    // `q.push(x)` and the rest of what only a queue does; what it shares with a list, such as
    // `len` and `contains`, is a list's.
    std::string heap_method(Expr* e) {
        Expr* recv = e->callee->lhs;
        Type* t = recv->type;
        if (uses_) uses_->add_heap(t);
        Type* et = t->elem;
        std::string l = ctype(t), el = ctype(et), p = tmp(), v = tmp(), r = tmp(), i = tmp();
        std::string head = "({ " + l + "* " + p + " = " + address(recv) + "; ";
        late_receiver(e, p, head);
        switch (e->bmethod) {
            case BMethod::push: return head + el + " " + v + " = " + value(e->args[0].value, et) + "; " + l + "_push(" + p + ", " + v + "); })";
            case BMethod::pop: {
                std::string o = ctype(e->type);
                return head + o + " " + r + " = " + zeros(e->type) + "; " + (is_niche_opt(e->type) ? "(void)" : r + ".has = ") +
                       l + "_pop(" + p + ", &" + r + ".v); " + r + "; })";
            }
            case BMethod::peek: {
                std::string o = ctype(e->type);
                return "({ const " + l + "* " + p + " = " + address(recv) + "; " + p + "->len ? " +
                       opt_some_init(e->type, o, p + "->ptr[0]") + " : (" + o + ")" + zeros(e->type) + "; })";
            }
            case BMethod::remove: {
                // Java's `remove(o)`: the first equal one along the array.
                std::string drop = is_copy(et) ? "" : drop_fn(et) + "(&" + p + "->ptr[" + i + "]); ";
                return InOrder() << head << el << " " << v << " = " << value(e->args[0].value, et) << "; cx_bool " << r << " = 0; for (cx_usize " << i << " = 0; " << i <<
                       " < " << p << "->len; " << i << "++) if (" << equal(et, p + "->ptr[" + i + "]", v, true) << ") { " << drop << "(void)" << l <<
                       "_take(" << p << ", " << i << "); " << r << " = 1; break; } " << r << "; })";
            }
            case BMethod::remove_marked: {
                Type* mt = e->args[0].value->type;
                return head + ctype(mt) + " " + v + " = " + value(e->args[0].value, mt) + "; " + l + "_remove_marked(" + p + ", " + v + ".ptr, " + v +
                       ".len, " + location(e->span) + "); })";
            }
            default: return "0";
        }
    }

    // --- slot maps (CLX-69) ------------------------------------------------------------------------

    // A slot map's functions, from the template `calx_slots.h`. They come before the glue's
    // bodies, which free and copy a slot map with them.
    std::string slots_decls(const Type* t) {
        const Type* el = t->elem;
        std::string c = ctype(t);
        std::string s = "#define CX_SL_T " + c + "\n#define CX_SL_NAME " + c + "\n#define CX_SL_E " + ctype(el) + "\n";
        if (!is_copy(el)) s += "#define CX_SL_DROP(cx_p) " + drop_fn(el) + "(cx_p)\n#define CX_SL_COPY(cx_p) " + copy_fn(el) + "(cx_p)\n";
        return s + no_debug("#include \"calx_slots.h\"\n");
    }

    // `m.insert(v)` and the rest of a slot map's methods.
    std::string slots_method(Expr* e) {
        Expr* recv = e->callee->lhs;
        Type* t = recv->type;
        if (uses_) uses_->add_slots(t);
        Type* et = t->elem;
        std::string m = ctype(t), el = ctype(et), p = tmp(), v = tmp(), r = tmp(), f = tmp();
        auto arg = [&](std::size_t k) { return value(e->args[k].value, e->args[k].value->type); };
        std::string head = "({ " + m + "* " + p + " = " + address(recv) + "; ";
        std::string view = "({ const " + m + "* " + p + " = " + address(recv) + "; ";
        if (late_receiver(e, p, head)) view = head;
        std::string o = e->type ? ctype(e->type) : "";
        switch (e->bmethod) {
            case BMethod::len: return "((cx_usize)(" + expr(recv) + ").count)";
            case BMethod::is_empty: return "((" + expr(recv) + ").count == 0)";
            case BMethod::capacity: return "(" + expr(recv) + ").cap";
            case BMethod::insert: return head + el + " " + v + " = " + value(e->args[0].value, et) + "; " + m + "_insert(" + p + ", " + v + "); })";
            case BMethod::remove:
                return head + "cx_handle " + v + " = " + arg(0) + "; " + o + " " + r + " = " + zeros(e->type) + "; " +
                       (is_niche_opt(e->type) ? "(void)" : r + ".has = ") + m + "_take(" + p + ", " + v + ", &" + r + ".v); " + r + "; })";
            case BMethod::contains: return view + "cx_handle " + v + " = " + arg(0) + "; " + m + "_find(" + p + ", " + v + ") != 0; })";
            case BMethod::get:
                return view + "cx_handle " + v + " = " + arg(0) + "; const " + el + "* " + f + " = " + m + "_find(" + p + ", " + v + "); " + o +
                       " " + r + " = " + zeros(e->type) + "; if (" + f + ") { " + r + ".v = *" + f + "; " + opt_mark_has(e->type, r) + "} " + r + "; })";
            case BMethod::clear: return head + m + "_clear(" + p + "); })";
            case BMethod::reserve: return head + "cx_usize " + v + " = " + arg(0) + "; " + m + "_reserve(" + p + ", " + v + "); })";
            case BMethod::handles:
                // A list just big enough.
                return view + o + " " + r + " = " + zeros(e->type) + "; if (" + p + "->count) { " + r + ".ptr = (cx_handle*)cx_alloc(" + p +
                       "->count * sizeof(cx_handle)); " + r + ".len = " + r + ".cap = " + p + "->count; " + m + "_handles(" + p + ", " + r +
                       ".ptr); } " + r + "; })";
            default: return "0";
        }
    }

    // --- sorted maps and sets (D112) -------------------------------------------------------------

    // A sorted table's functions, from the template `calx_btree.h`. They come before the glue's
    // bodies, which free, copy and go over a tree with them.
    std::string sorted_decls(const Type* t) {
        bool map = t->kind == TypeKind::map;
        const Type* k = table_key(t);
        std::string c = ctype(t);
        std::string s = "#define CX_BT_T " + c + "\n#define CX_BT_NAME " + c + "\n#define CX_BT_K " + ctype(k) + "\n";
        if (map) s += "#define CX_BT_V " + ctype(t->elem) + "\n";
        s += "#define CX_BT_KL " + lookup_ctype(t) + "\n#define CX_BT_LOOK(cx_lk) " + sorted_look(t, "(cx_lk)") +
             "\n#define CX_BT_LESS(cx_la, cx_lb) " + sorted_less(t, "(cx_la)", "(cx_lb)") + "\n";
        if (scalar_order(k)) s += "#define CX_BT_SCALAR\n";
        if (!is_copy(k)) s += "#define CX_BT_DROP_K(cx_p) " + drop_fn(k) + "(cx_p)\n#define CX_BT_COPY_K(cx_p) " + copy_fn(k) + "(cx_p)\n";
        if (map && !is_copy(t->elem)) {
            s += "#define CX_BT_DROP_V(cx_p) " + drop_fn(t->elem) + "(cx_p)\n#define CX_BT_COPY_V(cx_p) " + copy_fn(t->elem) + "(cx_p)\n";
        }
        return s + no_debug("#include \"calx_btree.h\"\n");
    }
    // A key, a place, as it's looked up: a `String` as a `str`.
    static std::string sorted_look(const Type* t, const std::string& k) { return str_key(t) ? "cx_sv(" + k + ")" : k; }
    // Whether the looked-up key `a` comes before `b`, both places.
    std::string sorted_less(const Type* t, const std::string& a, const std::string& b) {
        return str_key(t) ? "(cx_str_cmp(" + a + ", " + b + ") < 0)" : less(table_key(t), a, b);
    }
    std::string sorted_leaf(const Type* t) const { return ctype(t) + "_leaf"; }
    // `body`, whose lines are already indented one step past `indent`, for each key of the sorted
    // table `tab` (`a.`, `v.` or `p->`), in order, as `cx_l->k[i]`, with its value `cx_l->v[i]`.
    std::string each_sorted(const Type* t, const std::string& tab, const std::string& indent, const std::string& body) const {
        std::string lf = sorted_leaf(t);
        std::string s = indent + "for (const " + lf + "* cx_l = (const " + lf + "*)" + tab + "first; cx_l; cx_l = cx_l->next) {\n" + indent +
                        "    for (cx_u32 i = 0; i < cx_l->n; i++) {\n";
        for (std::size_t at = 0; at < body.size();) {
            std::size_t end = body.find('\n', at);
            s += "    " + body.substr(at, end - at + 1);
            at = end + 1;
        }
        return s + indent + "    }\n" + indent + "}\n";
    }

    // The key of `m.insert(k, v)` and the like, worked out into `key` before the value is. If the
    // value can leave the statement, a `try` in it say, a key that must be dropped then waits in
    // one of the statement's temporaries, and `then` moves it into `key` once the value is out.
    struct HeldKey {
        std::string first, then;
    };
    HeldKey held_key(Expr* a, Type* k, Expr* later, const std::string& key) {
        if (is_copy(k) || !later || !may_exit(later)) return {ctype(k) + " " + key + " = " + value(a, k) + "; ", std::string()};
        std::string t = tmp();
        frames_.back().temps.push_back({t, k});
        return {t + " = " + value(a, k) + "; ", ctype(k) + " " + key + " = " + t + "; " + t + " = " + zero(k) + "; "};
    }

    // `m.insert(k, v)` and the rest, on a sorted table. The receiver is found first, then the
    // arguments, in order.
    std::string sorted_method(Expr* e) {
        Expr* recv = e->callee->lhs;
        Type* t = recv->type;
        if (uses_) uses_->add_table(t);
        bool map = t->kind == TypeKind::map;
        Type* k = table_key(t);
        std::string tc = ctype(t), lf = sorted_leaf(t), p = tmp(), key = tmp(), r = tmp();
        std::string head = "({ " + tc + "* " + p + " = " + address(recv) + "; ";
        std::string view = "({ const " + tc + "* " + p + " = " + address(recv) + "; ";
        if (late_receiver(e, p, head)) view = head;
        auto look = [&](Expr* a) { return lookup_ctype(t) + " " + key + " = " + lookup_value(a, t) + "; "; };
        std::string o = ctype(e->type);
        switch (e->bmethod) {
            case BMethod::len: return "(" + expr(recv) + ").len";
            case BMethod::is_empty: return "((" + expr(recv) + ").len == 0)";
            case BMethod::insert: {
                HeldKey hk = held_key(e->args[0].value, k, map ? e->args[1].value : nullptr, key);
                std::string s = head + hk.first;
                if (!map) return s + tc + "_put(" + p + ", " + key + "); })";
                std::string v = tmp();
                return s + ctype(t->elem) + " " + v + " = " + value(e->args[1].value, t->elem) + "; " + hk.then + tc + "_put(" + p + ", " +
                       key + ", " + v + "); })";
            }
            case BMethod::contains: return view + look(e->args[0].value) + tc + "_has(" + p + ", " + key + "); })";
            case BMethod::get:
                return view + look(e->args[0].value) + "const " + ctype(t->elem) + "* " + r + " = " + tc + "_at(" + p + ", " + key + "); " + r +
                       " ? " + opt_some_init(e->type, o, "*" + r) + " : (" + o + ")" + zeros(e->type) + "; })";
            case BMethod::remove:
                if (!map) return head + look(e->args[0].value) + "(void)" + tc + "_del(" + p + ", " + key + "); })";
                return head + look(e->args[0].value) + o + " " + r + " = " + zeros(e->type) + "; " + (is_niche_opt(e->type) ? "(void)" : r + ".has = ") +
                       tc + "_del(" + p + ", " + key + ", &" + r + ".v); " + r + "; })";
            case BMethod::clear: return tc + "_clear(" + address(recv) + ")";
            case BMethod::first:
                return view + o + " " + r + " = " + zeros(e->type) + "; if (" + p + "->root) { " + r + ".v = ((const " + lf + "*)" + p + "->first)->k[0]; " +
                       opt_mark_has(e->type, r) + "} " + r + "; })";
            case BMethod::last: {
                std::string l = tmp();
                return view + o + " " + r + " = " + zeros(e->type) + "; if (" + p + "->root) { const " + lf + "* " + l + " = (const " + lf + "*)" + p +
                       "->last; " + r + ".v = " + l + "->k[" + l + "->n - 1]; " + opt_mark_has(e->type, r) + "} " + r + "; })";
            }
            case BMethod::pop_first: case BMethod::pop_last: {
                std::string last = e->bmethod == BMethod::pop_last ? "1" : "0";
                return head + o + " " + r + " = " + zeros(e->type) + "; " + (is_niche_opt(e->type) ? "(void)" : r + ".has = ") + tc + "_pop(" + p + ", " + last + ", " +
                       (map ? "&" + r + ".v.f0, &" + r + ".v.f1" : "&" + r + ".v") + "); " + r + "; })";
            }
            case BMethod::ceiling: case BMethod::higher: case BMethod::floor: case BMethod::lower: {
                const char* how = e->bmethod == BMethod::ceiling ? "0" : e->bmethod == BMethod::higher ? "1" : e->bmethod == BMethod::floor ? "2" : "3";
                return view + look(e->args[0].value) + "const " + ctype(k) + "* " + r + " = " + tc + "_near(" + p + ", " + key + ", " + how +
                       "); " + r + " ? " + opt_some_init(e->type, o, "*" + r) + " : (" + o + ")" + zeros(e->type) + "; })";
            }
            default: return "0";
        }
    }

    // A map's `put` always goes inline where its values are aggregates, which C passes through
    // memory: the caller builds the value with narrow stores that `put` then reads back wide to
    // copy it into its slot, a store that can't be forwarded to the load. Inline, the value is
    // built in the slot. Reading NBT's compounds took a tenth less time (CLX-230).
    static bool inline_put(const Type* t) { return t->kind == TypeKind::map && is_view_type(t->elem); }

    bool has_hand_in(const Type* t, int prop, std::unordered_set<const Type*>& seen) const {
        if (!seen.insert(t).second) return false;
        if (hand(t, prop)) return true;
        for (const Type* child : held(t)) {
            if (has_hand_in(child, prop, seen)) return true;
        }
        return false;
    }

    bool lookup_path_is_pure(const Type* t, std::unordered_set<const Type*>& seen) const {
        if (!seen.insert(t).second) return true;
        if (hand(t, prop_equal)) return false;
        if (t->kind == TypeKind::map || t->kind == TypeKind::set) {
            const Type* k = table_key(t);
            if (t->table == TableKind::native || t->table == TableKind::linked) {
                std::unordered_set<const Type*> hash_seen;
                if (has_hand_in(k, prop_hash, hash_seen)) return false;
            }
            if (t->table == TableKind::java && prog_.java_ordered.count(k)) {
                std::unordered_set<const Type*> order_seen;
                if (has_hand_in(k, prop_order, order_seen)) return false;
            }
        }
        for (const Type* child : held(t)) {
            if (!lookup_path_is_pure(child, seen)) return false;
        }
        return true;
    }

    std::string lookup_attr(const Type* t) const {
        const Type* k = table_key(t);
        std::unordered_set<const Type*> seen;
        if (!lookup_path_is_pure(k, seen)) return "CX_INLINE ";
        if (t->table == TableKind::java && prog_.java_ordered.count(k)) {
            std::unordered_set<const Type*> order_seen;
            if (has_hand_in(k, prop_order, order_seen)) return "CX_INLINE ";
        }
        return "CX_LOOKUP ";
    }

    std::string table_decls(const Type* t, const char* link = "static ") {
        if (t->table == TableKind::sorted) return sorted_decls(t);
        if (t->table == TableKind::fastutil) return otable_decls(t, link);
        if (t->table == TableKind::java) return jtable_decls(t, link);
        bool map = t->kind == TypeKind::map;
        std::string lk(link);
        std::string inl_lk = lk == "static " ? "static inline " : lk;
        return fill(lookup_attr(t) + "cx_usize $find(const $T* m, $KL k, cx_u64 h);\n" +
                        lk + "void $grow($T* m, cx_usize buckets);\n" +
                        (map ? std::string(inline_put(t) ? "CX_INLINE " : inl_lk) + "void $put($T* m, $K k, $V v);\n"
                             : inl_lk + "void $put($T* m, $K k);\n") +
                        (t->table != TableKind::linked ? ""
                         : map                         ? lk + "void $putend($T* m, $K k, $V v, cx_bool front);\n"
                                                       : lk + "void $putend($T* m, $K k, cx_bool front);\n") +
                        lk + "void $clear($T* m);\n" + lk + "void $reserve($T* m, cx_usize n);\n",
                    table_names(t));
    }

    // Finding a key looks at the 16 control bytes from where its hash points, and at each slot
    // whose byte is the hash's top 7 bits; an EMPTY byte among the 16 means it isn't there.
    // Putting a key that's there replaces its value and drops the key given. Growing moves every
    // value into a new table, so it's out of line: it's rare, and `put` stays small. A linked
    // table also keeps its list: a new key goes on its end (D109). Growing goes over the old
    // slots in order, as for any table, since following the list would miss the cache at every
    // key: each key's old links go with it, and its new slot is left in its old links' place, so a
    // second pass can turn each old neighbour into its new slot.
    std::string table_bodies(const Type* t, const char* link = "static ", bool ext_only = false) {
        if (t->table == TableKind::sorted) return "";
        if (t->table == TableKind::fastutil) return otable_bodies(t, link, ext_only);
        if (t->table == TableKind::java) return jtable_bodies(t, link, ext_only);
        std::string lk(link);
        std::string inl_lk = lk == "static " ? "static inline " : lk;
        bool map = t->kind == TypeKind::map, linked = t->table == TableKind::linked;
        const Type* k = table_key(t);
        bool sk = skey(t);
        std::string at_i = own_slot(t, "m->", "i"), at_j = own_slot(t, "m->", "j");
        // A String key is compared with the key it would be, worked out once for the lookup
        // (CLX-316).
        std::string eq = sk          ? "cx_skey_eq(&" + slot_key(t, at_i) + ", &q)"
                         : str_key(t) ? "cx_str_eq(cx_sv(" + slot_key(t, at_i) + "), k)"
                                      : equal(k, slot_key(t, at_i), "k", true);
        std::string eqj = sk          ? "cx_skey_eq(&" + slot_key(t, at_j) + ", &q)"
                          : str_key(t) ? "cx_str_eq(cx_sv(" + slot_key(t, at_j) + "), cx_sv(k))"
                                       : equal(k, slot_key(t, at_j), "k", true);
        std::string drop_slots = slot_plain(t) ? std::string() : each_full("m->", "    ", "        " + drop_slot(t, at_i) + "\n");
        std::string move_slot = "            cx_u64 h = " + key_hash(t, slot_key(t, at_i)) +
                                ";\n            cx_usize j = cx_table_free_slot(ctrl, mask, h);\n"
                                "            cx_table_set(ctrl, mask, j, cx_table_tag(h));\n"
                                "            CX_SLOT($S, ctrl, mask, j) = " + at_i + ";\n";
        std::string move_slots;
        if (linked) {
            // Each key's old links go with it, and its new place plus 1 is left where its link
            // back was. With the old list's head made 0, the new list's head's own place, a
            // second pass turns each old neighbour into its new place without a branch.
            move_slots = "        cx_u32* old = cx_lk_links(m->ctrl, m->mask);\n" +
                         each_full("m->", "        ", move_slot + "            link[2 * j + 2] = old[2 * i + 2];\n"
                                                                  "            link[2 * j + 3] = old[2 * i + 3];\n"
                                                                  "            old[2 * i + 2] = (cx_u32)j + 1;\n") +
                         "        cx_u32 first = old[1], last = old[0];\n"
                         "        old[0] = 0;\n" +
                         each_full("m->", "        ", "            cx_usize at = old[2 * i + 2];\n"
                                                    "            link[2 * at] = old[2 * link[2 * at]];\n"
                                                    "            link[2 * at + 1] = old[2 * link[2 * at + 1]];\n") +
                         "        link[1] = old[2 * first];\n"
                         "        link[0] = old[2 * last];\n";
        } else {
            move_slots = each_full("m->", "        ", move_slot);
        }
        std::string replace;
        if (map) {
            if (!is_copy(t->elem)) replace += "                " + drop_fn(t->elem) + "(&" + at_j + ".f1);\n";
            replace += "                " + at_j + ".f1 = v;\n";
        }
        if (!is_copy(k)) replace += "                " + drop_fn(k) + "(&k);\n";
        // `$put`, and a linked table's `$putend`, which puts a key at the front or the back,
        // moving it there if it's in the table already.
        auto put_fn = [&](bool end) {
            std::string s = end             ? lk + "void $putend($T* m, $params, cx_bool front) {\n"
                            : inline_put(t) ? "CX_INLINE void $put($T* m, $params) {\n"
                                            : inl_lk + "void $put($T* m, $params) {\n";
            s += R"(    cx_u64 h = $hash;
    cx_u8 tag = cx_table_tag(h);
$probeput    cx_usize pos = (cx_usize)h & m->mask, stride = 0, i = CX_NOT_FOUND;
    // One probe finds the key, or the first free slot on the way to where it would be.
    for (;;) {
        const cx_u8* g = m->ctrl + pos;
        for (cx_u32 bits = cx_group_match(g, tag); bits; bits &= bits - 1) {
            cx_usize j = (pos + (cx_usize)__builtin_ctz(bits)) & m->mask;
            if ($eqj) {
$replace)";
            if (end) s += "                cx_lk_move(cx_lk_links(m->ctrl, m->mask), j, front);\n";
            s += R"(                return;
            }
        }
        cx_u32 free = cx_group_free(g);
        if (free && i == CX_NOT_FOUND) i = (pos + (cx_usize)__builtin_ctz(free)) & m->mask;
        if (cx_group_empty(g)) break;
        stride += CX_GROUP;
        pos = (pos + stride) & m->mask;
    }
    if (__builtin_expect(m->ctrl[i] < 0x80, 0)) i = (cx_usize)__builtin_ctz(cx_group_free(m->ctrl));
    if (__builtin_expect(m->growth == 0 && m->ctrl[i] == CX_CTRL_EMPTY, 0)) {
        $grow(m, cx_table_grown(m->mask ? m->mask + 1 : 0, m->len));
        i = cx_table_free_slot(m->ctrl, m->mask, h);
    }
    m->growth -= m->ctrl[i] == CX_CTRL_EMPTY;
    cx_table_set(m->ctrl, m->mask, i, cx_table_tag(h));
    CX_SLOT($S, m->ctrl, m->mask, i) = $new;
    m->len++;
)";
            if (end) s += "    if (front) cx_lk_push_front(cx_lk_links(m->ctrl, m->mask), i);\n"
                          "    else cx_lk_push_back(cx_lk_links(m->ctrl, m->mask), i);\n";
            else if (linked) s += "    cx_lk_push_back(cx_lk_links(m->ctrl, m->mask), i);\n";
            return s + "}\n";
        };
        auto names = table_names(t);
        names.insert(names.begin(), {
            {"$eqj", eqj}, {"$eq", eq}, {"$hash", hash_value(k, "k")}, {"$lookup", as_lookup(t, "k")}, {"$replace", replace},
            {"$probeput", sk ? "    cx_skey q = cx_skey_probe(cx_sv(k));\n" : ""},
            {"$probe", sk ? "    cx_skey q = cx_skey_probe(k);\n" : ""},
            {"$dropall", drop_slots}, {"$params", map ? "$K k, $V v" : "$K k"},
            {"$new", map ? (sk ? "($S){ .f0 = cx_skey_own(k), .f1 = v }" : "($S){ .f0 = k, .f1 = v }") : (sk ? "cx_skey_own(k)" : "k")},
            {"$moveall", move_slots}, {"$xnew", table_extra(t, "buckets")}, {"$xold", table_extra(t, "m->mask + 1")},
            // A linked table's list's slots are `cx_u32`s, and its head starts empty.
            {"$growhead", linked ? "    if (buckets > (cx_usize)1 << 31) cx_panic_capacity();\n" : ""},
            {"$growlist", linked ? "    cx_u32* link = cx_lk_links(ctrl, mask);\n    link[0] = link[1] = 0;\n" : ""},
            {"$clearlist", linked ? "    cx_u32* link = cx_lk_links(m->ctrl, m->mask);\n    link[0] = link[1] = 0;\n" : ""},
        });
        std::string find_src = lookup_attr(t) + R"(cx_usize $find(const $T* m, $KL k, cx_u64 h) {
    cx_u8 tag = cx_table_tag(h);
$probe    cx_usize pos = (cx_usize)h & m->mask, stride = 0;
    for (;;) {
        const cx_u8* g = m->ctrl + pos;
        for (cx_u32 bits = cx_group_match(g, tag); bits; bits &= bits - 1) {
            cx_usize i = (pos + (cx_usize)__builtin_ctz(bits)) & m->mask;
            if ($eq) return i;
        }
        if (cx_group_empty(g)) return CX_NOT_FOUND;
        stride += CX_GROUP;
        pos = (pos + stride) & m->mask;
    }
}
)";
        if (ext_only) {
            return fill(find_src + (inline_put(t) ? put_fn(false) : std::string()), names);
        }
        return fill(find_src + lk + R"(__attribute__((noinline)) void $grow($T* m, cx_usize buckets) {
$growhead    cx_u8* ctrl = cx_table_alloc(buckets, sizeof($S), $xnew);
    cx_usize mask = buckets - 1;
$growlist    if (m->mask) {
$moveall        cx_table_free(m->ctrl, m->mask + 1, sizeof($S), $xold);
    }
    m->ctrl = ctrl;
    m->mask = mask;
    m->growth = cx_table_capacity(buckets) - m->len;
}
)" + put_fn(false) + (linked ? put_fn(true) : std::string()) + lk + R"(void $clear($T* m) {
    if (!m->mask) return;
$dropall    __builtin_memset(m->ctrl, CX_CTRL_EMPTY, m->mask + 1 + CX_GROUP);
    m->len = 0;
    m->growth = cx_table_capacity(m->mask + 1);
$clearlist}
)" + lk + R"(void $reserve($T* m, cx_usize n) {
    if (n <= m->growth) return;
    cx_usize b = cx_table_buckets_for(m->len + n);
    if (m->mask && b < m->mask + 1) b = m->mask + 1;
    $grow(m, b);
}
)", names);
    }


    // --- Java's tables (D105) --------------------------------------------------------------------

    std::vector<std::pair<std::string, std::string>> jtable_names(const Type* t) {
        bool map = t->kind == TypeKind::map;
        return {
            {"$find", table_fn("find", t)}, {"$tfind", table_fn("tfind", t)}, {"$puth", table_fn("puth", t)},
            {"$put", table_fn("put", t)}, {"$ciah", table_fn("ciah", t)}, {"$cia", table_fn("cia", t)},
            {"$take", table_fn("take", t)}, {"$clear", table_fn("clear", t)},
            {"$order", table_fn("jorder", t)}, {"$ORD", java_order(t)}, {"$N", jnode(t)}, {"$T", ctype(t)},
            {"$S", ctype(slot_type(t))}, {"$KL", lookup_ctype(t)}, {"$K", ctype(table_key(t))},
            {"$V", map ? ctype(t->elem) : std::string()},
        };
    }

    std::string jtable_decls(const Type* t, const char* link = "static ") {
        bool map = t->kind == TypeKind::map;
        std::string lk(link);
        std::string inl_lk = lk == "static " ? "static inline " : lk;
        std::string s;
        if (prog_.java_ordered.count(table_key(t))) s += lk + "int $order(const void* nodes, cx_i32 a, cx_i32 b);\n";
        s += lk + "cx_i32 $tfind(const $T* m, cx_i32 p, cx_i32 h, $KL k);\n" +
             lookup_attr(t) + "cx_i32 $find(const $T* m, $KL k, cx_i32 h);\n";
        s += map ? inl_lk + "void $put($T* m, $K k, $V v);\n" + inl_lk + "void $puth($T* m, $K k, $V v, cx_i32 h);\n" +
                       inl_lk + "cx_bool $cia($T* m, $K k, $V v);\n" + inl_lk + "cx_bool $ciah($T* m, $K k, $V v, cx_i32 h);\n"
                 : inl_lk + "void $put($T* m, $K k);\n" + inl_lk + "void $puth($T* m, $K k, cx_i32 h);\n";
        s += inl_lk + "cx_i32 $take($T* m, $KL k, cx_i32 h);\n" + lk + "void $clear($T* m);\n";
        return fill(s, jtable_names(t));
    }

    // Finding a key goes down its bin, comparing hashes, then keys: a list in order, or a tree by
    // hash, and by `Order` among equal hashes where the keys have it. `put` adds a key at the end
    // of its list, which becomes a tree with its ninth; `cia`, Java's `computeIfAbsent`, adds one
    // at the front. What doesn't depend on the key's type, growing and the trees, is the
    // runtime's, in calx_jtable.c.
    std::string jtable_bodies(const Type* t, const char* link = "static ", bool ext_only = false) {
        std::string lk(link);
        std::string inl_lk = lk == "static " ? "static inline " : lk;
        bool map = t->kind == TypeKind::map;
        const Type* k = table_key(t);
        const Type* slot = slot_type(t);
        bool ordered = prog_.java_ordered.count(k) != 0;
        bool text = k->kind == TypeKind::str || k->kind == TypeKind::string;
        auto key_at = [&](const std::string& node) { return slot_key(t, "m->nodes[" + node + "].v"); };
        // A key in a node against the lookup's `k`, and against the key `k` being added.
        auto eq_look = [&](const std::string& node) {
            return str_key(t) ? "cx_str_eq(cx_sv(" + key_at(node) + "), k)" : equal(k, key_at(node), "k", true);
        };
        auto eq_key = [&](const std::string& node) {
            return str_key(t) ? "cx_str_eq(cx_sv(" + key_at(node) + "), cx_sv(k))" : equal(k, key_at(node), "k", true);
        };
        std::string replace;
        if (map) {
            if (!is_copy(t->elem)) replace += "                " + drop_fn(t->elem) + "(&m->nodes[j].v.f1);\n";
            replace += "                m->nodes[j].v.f1 = v;\n";
        }
        if (!is_copy(k)) replace += "                " + drop_fn(k) + "(&k);\n";
        std::string drop_both;
        if (!is_copy(k)) drop_both += "                " + drop_fn(k) + "(&k);\n";
        if (map && !is_copy(t->elem)) drop_both += "                " + drop_fn(t->elem) + "(&v);\n";
        std::string order_step, order_fn;
        if (ordered) {
            std::string a = slot_key(t, "nd[a].v"), b = slot_key(t, "nd[b].v");
            std::string cmp_ab = text ? "cx_jt_str_order(" + (k->kind == TypeKind::string ? "cx_sv(" + a + "), cx_sv(" + b + ")" : a + ", " + b) + ")"
                                      : compare(k, a, b);
            order_fn = lk + "int $order(const void* nodes, cx_i32 a, cx_i32 b) {\n    const $N* nd = (const $N*)nodes;\n    return " +
                       cmp_ab + ";\n}\n";
            std::string kp = key_at("p");
            std::string cmp_kp = text ? "cx_jt_str_order(k, " + (k->kind == TypeKind::string ? "cx_sv(" + kp + ")" : kp) + ")"
                                      : compare(k, "k", kp);
            order_step = "            int d = " + cmp_kp + ";\n            if (d) {\n                p = d < 0 ? m->tree[p].left : m->tree[p].right;\n"
                         "                continue;\n            }\n";
        }
        std::string drop_all = is_copy(slot) ? std::string() : each_slot_unordered(t, "m->", "    ", "        " + drop_fn(slot) + "(&m->nodes[i].v);\n");
        auto names = jtable_names(t);
        names.insert(names.begin(), {
            {"$orderfn", order_fn}, {"$orderstep", order_step}, {"$eqp", eq_look("p")}, {"$eqi", eq_look("i")},
            {"$eqj", eq_key("j")}, {"$hash", "cx_jt_spread(" + java_hash_of(k, "k") + ")"}, {"$lookup", as_lookup(t, "k")},
            {"$replace", replace}, {"$dropboth", drop_both}, {"$dropall", drop_all},
            {"$params", map ? "$K k, $V v" : "$K k"}, {"$putargs", map ? "k, v" : "k"},
            {"$new", map ? "($S){ .f0 = k, .f1 = v }" : "k"},
        });
        std::string find_src = lookup_attr(t) + R"(cx_i32 $find(const $T* m, $KL k, cx_i32 h) {
    if (__builtin_expect(!m->cap, 0)) return -1;
    cx_i32 head = m->heads[(cx_u32)h & (m->cap - 1)];
    if (head == 0) return -1;
    if (__builtin_expect(head > 0, 1)) {
        cx_i32 i = head - 1;
        if (__builtin_expect(m->nodes[i].hash == h && $eqi, 1)) return i;
        for (i = m->nodes[i].next; i >= 0; i = m->nodes[i].next) {
            if (m->nodes[i].hash == h && $eqi) return i;
        }
        return -1;
    }
    return $tfind(m, -head - 1, h, k);
}
)";
        if (ext_only) return fill(find_src, names);
        std::string s = "$orderfn " + lk + R"(cx_i32 $tfind(const $T* m, cx_i32 p, cx_i32 h, $KL k) {
    while (p >= 0) {
        cx_i32 ph = m->nodes[p].hash;
        if (ph > h) p = m->tree[p].left;
        else if (ph < h) p = m->tree[p].right;
        else if ($eqp) return p;
        else {
$orderstep            // The same hash, and keys nothing orders: it could be on either side.
            if (m->tree[p].right >= 0) {
                cx_i32 q = $tfind(m, m->tree[p].right, h, k);
                if (q >= 0) return q;
            }
            p = m->tree[p].left;
        }
    }
    return -1;
}
)" + find_src + inl_lk + R"(void $put($T* m, $params) {
    $puth(m, $putargs, $hash);
}
)" + inl_lk + R"(void $puth($T* m, $params, cx_i32 h) {
    if (__builtin_expect(!m->cap, 0)) cx_jt_resize(&m->t, sizeof($N), $ORD);
    cx_u32 b = (cx_u32)h & (m->cap - 1);
    cx_i32 head = m->heads[b], x;
    if (head == 0) {
        x = cx_jt_alloc_node(&m->t, sizeof($N));
        m->nodes[x] = ($N){ h, -1, $new };
        m->heads[b] = x + 1;
    } else if (__builtin_expect(head > 0, 1)) {
        cx_i32 j = head - 1, n = 0;
        for (;;) {
            if (m->nodes[j].hash == h && $eqj) {
$replace                return;
            }
            if (m->nodes[j].next < 0) break;
            j = m->nodes[j].next;
            n++;
        }
        x = cx_jt_alloc_node(&m->t, sizeof($N));
        m->nodes[x] = ($N){ h, -1, $new };
        m->nodes[j].next = x;
        if (__builtin_expect(n >= 7, 0)) cx_jt_treeify_bin(&m->t, sizeof($N), $ORD, h);
    } else {
        cx_i32 j = $tfind(m, -head - 1, h, $lookup);
        if (j >= 0) {
$replace            return;
        }
        x = cx_jt_alloc_node(&m->t, sizeof($N));
        m->nodes[x] = ($N){ h, -1, $new };
        cx_jt_tree_put(&m->t, sizeof($N), $ORD, b, x);
    }
    if (__builtin_expect(m->order != 0, 0)) cx_jt_order_add(&m->t, x);
    if (__builtin_expect(++m->len > m->thr, 0)) cx_jt_resize(&m->t, sizeof($N), $ORD);
}
)";
        if (map) s += inl_lk + R"(cx_bool $cia($T* m, $K k, $V v) {
    return $ciah(m, k, v, $hash);
}
)" + inl_lk + R"(cx_bool $ciah($T* m, $K k, $V v, cx_i32 h) {
    if (__builtin_expect(m->len > m->thr || !m->cap, 0)) cx_jt_resize(&m->t, sizeof($N), $ORD);
    cx_u32 b = (cx_u32)h & (m->cap - 1);
    cx_i32 head = m->heads[b], x;
    if (__builtin_expect(head < 0, 0)) {
        if ($tfind(m, -head - 1, h, $lookup) >= 0) {
$dropboth            return 0;
        }
        x = cx_jt_alloc_node(&m->t, sizeof($N));
        m->nodes[x] = ($N){ h, -1, $new };
        cx_jt_tree_put(&m->t, sizeof($N), $ORD, b, x);
    } else {
        cx_i32 n = 0;
        for (cx_i32 j = head - 1; j >= 0; j = m->nodes[j].next, n++) {
            if (m->nodes[j].hash == h && $eqj) {
$dropboth                return 0;
            }
        }
        x = cx_jt_alloc_node(&m->t, sizeof($N));
        m->nodes[x] = ($N){ h, head - 1, $new };
        m->heads[b] = x + 1;
        if (__builtin_expect(n >= 7, 0)) cx_jt_treeify_bin(&m->t, sizeof($N), $ORD, h);
    }
    if (__builtin_expect(m->order != 0, 0)) cx_jt_order_add(&m->t, x);
    m->len++;
    return 1;
}
)";
        s += inl_lk + R"(cx_i32 $take($T* m, $KL k, cx_i32 h) {
    if (!m->cap) return -1;
    cx_u32 b = (cx_u32)h & (m->cap - 1);
    cx_i32 head = m->heads[b];
    if (__builtin_expect(head < 0, 0)) {
        cx_i32 z = $tfind(m, -head - 1, h, k);
        if (z >= 0) {
            cx_jt_tree_remove(&m->t, sizeof($N), b, z);
            if (__builtin_expect(m->order != 0, 0)) cx_jt_order_drop(&m->t, z);
            m->len--;
        }
        return z;
    }
    for (cx_i32 i = head - 1, before = -1; i >= 0; before = i, i = m->nodes[i].next) {
        if (m->nodes[i].hash == h && $eqi) {
            if (before < 0) m->heads[b] = m->nodes[i].next + 1;
            else m->nodes[before].next = m->nodes[i].next;
            if (__builtin_expect(m->order != 0, 0)) cx_jt_order_drop(&m->t, i);
            m->len--;
            return i;
        }
    }
    return -1;
}
)" + lk + R"(void $clear($T* m) {
$dropall    cx_jt_clear(&m->t);
}
)";
        return fill(s, names);
    }

    // `m.insert(k, v)` and the rest, on a Java table.
    std::string jtable_method(Expr* e) {
        Expr* recv = e->callee->lhs;
        Type* t = recv->type;
        bool map = t->kind == TypeKind::map;
        Type* k = table_key(t);
        std::string tc = ctype(t), p = tmp(), key = tmp(), i = tmp();
        std::string head = "({ " + tc + "* " + p + " = " + address(recv) + "; ";
        std::string view = "({ const " + tc + "* " + p + " = " + address(recv) + "; ";
        if (late_receiver(e, p, head)) view = head;
        auto look = [&](Expr* a) { return lookup_ctype(t) + " " + key + " = " + lookup_value(a, t) + "; "; };
        auto found = [&](Expr* a) -> std::string {
            return InOrder() << look(a) << "cx_i32 " << i << " = " << table_fn("find", t) << "(" << p << ", " << key << ", " << lookup_hash(t, key, a) << "); ";
        };
        std::string slot = p + "->nodes[" + i + "].v";
        std::string release = "cx_jt_release(&" + p + "->t, sizeof(" + jnode(t) + "), " + i + "); ";
        switch (e->bmethod) {
            case BMethod::len: return "(" + expr(recv) + ").len";
            case BMethod::is_empty: return "((" + expr(recv) + ").len == 0)";
            case BMethod::insert: case BMethod::compute_if_absent: {
                HeldKey hk = held_key(e->args[0].value, k, map ? e->args[1].value : nullptr, key);
                std::string s = head + hk.first;
                if (!map) {
                    if (str_key(t)) {
                        return s + hk.then + table_fn("puth", t) + "(" + p + ", " + key + ", " +
                               lookup_hash(t, as_lookup(t, key), e->args[0].value) + "); })";
                    }
                    return s + table_fn("put", t) + "(" + p + ", " + key + "); })";
                }
                std::string v = tmp();
                s += ctype(t->elem) + " " + v + " = " + value(e->args[1].value, t->elem) + "; " + hk.then;
                if (str_key(t)) {
                    return s + table_fn(e->bmethod == BMethod::insert ? "puth" : "ciah", t) + "(" + p + ", " + key + ", " + v +
                           ", " + lookup_hash(t, as_lookup(t, key), e->args[0].value) + "); })";
                }
                return s + table_fn(e->bmethod == BMethod::insert ? "put" : "cia", t) + "(" + p + ", " + key + ", " + v + "); })";
            }
            case BMethod::contains: return view + found(e->args[0].value) + i + " >= 0; })";
            case BMethod::get: {
                std::string o = ctype(e->type);
                return view + found(e->args[0].value) + i + " < 0 ? (" + o + ")" + zeros(e->type) + " : " + opt_some_init(e->type, o, slot + ".f1") + "; })";
            }
            case BMethod::remove: {
                std::string s = InOrder() << head << look(e->args[0].value) << "cx_i32 " << i << " = " << table_fn("take", t) << "(" << p << ", " << key << ", " <<
                                lookup_hash(t, key, e->args[0].value) << "); ";
                std::string drop_key = is_copy(k) ? std::string() : drop_fn(k) + "(&" + slot_key(t, slot) + "); ";
                if (!map) return s + "if (" + i + " >= 0) { " + drop_key + release + "} })";
                std::string o = ctype(e->type), r = tmp();
                return s + o + " " + r + " = " + zeros(e->type) + "; if (" + i + " >= 0) { " + r + ".v = " + slot + ".f1; " + opt_mark_has(e->type, r) + drop_key +
                       release + "} " + r + "; })";
            }
            case BMethod::clear: return table_fn("clear", t) + "(" + address(recv) + ")";
            case BMethod::keep_order: return "cx_jt_keep_order(&(" + address(recv) + ")->t, sizeof(" + jnode(t) + "))";
            case BMethod::forget_order: return "cx_jt_forget_order(&(" + address(recv) + ")->t)";
            case BMethod::keeps_order: return "((" + expr(recv) + ").order != 0)";
            case BMethod::reserve:
                return head + "cx_usize " + key + " = " + value(e->args[0].value, e->args[0].value->type) + "; cx_jt_reserve(&" + p +
                       "->t, sizeof(" + jnode(t) + "), " + java_order(t) + ", " + key + "); })";
            default: return "0";
        }
    }

    // --- fastutil's tables (D107) ----------------------------------------------------------------

    std::vector<std::pair<std::string, std::string>> otable_names(const Type* t) {
        bool map = t->kind == TypeKind::map;
        return {
            {"$find", table_fn("find", t)}, {"$alloc", table_fn("alloc", t)}, {"$rehash", table_fn("rehash", t)},
            {"$put", table_fn("put", t)}, {"$shift", table_fn("shift", t)}, {"$take", table_fn("take", t)},
            {"$clear", table_fn("clear", t)}, {"$reserve", table_fn("reserve", t)}, {"$trim", table_fn("trim", t)},
            {"$rmark", table_fn("rmark", t)}, {"$T", ctype(t)}, {"$S", ctype(slot_type(t))}, {"$KL", lookup_ctype(t)}, {"$K", ctype(table_key(t))},
            {"$V", map ? ctype(t->elem) : std::string()},
        };
    }

    std::string otable_decls(const Type* t, const char* link = "static ") {
        bool map = t->kind == TypeKind::map;
        std::string lk(link);
        std::string inl_lk = lk == "static " ? "static inline " : lk;
        return fill(lookup_attr(t) + "cx_i64 $find(const $T* m, $KL k, cx_u32 h);\n" +
                        lk + "void $alloc($T* m);\n" + lk + "void $rehash($T* m, cx_u32 nn);\n" +
                        (map ? inl_lk + "void $put($T* m, $K k, $V v);\n" : inl_lk + "void $put($T* m, $K k);\n") +
                        lk + "void $shift($T* m, cx_u32 pos);\n" + inl_lk + "cx_bool $take($T* m, $KL k, cx_u32 h, $S* out);\n" +
                        lk + "void $clear($T* m);\n" + lk + "void $reserve($T* m, cx_usize c);\n" + lk + "void $trim($T* m);\n" +
                        lk + "cx_usize* $rmark($T* m, const cx_bool* marks, cx_usize count, const char* at);\n",
                    otable_names(t));
    }

    // Finding a key probes from the slot its mixed hash picks to the first empty one. Putting one
    // adds it at that empty slot, and rehashes when the table was at `max_fill`. Taking one out
    // moves the keys after it in its run back into the gap, as fastutil's `shiftKeys` does, and
    // halves the table when it's a quarter full. Rehashing goes from the last slot down, as
    // fastutil's does, so each key lands where it would in fastutil's table. Integer keys mark
    // empty slots with 0 and keep the key 0 in slot `n`; other keys have a word per slot, which
    // keeps the 30 bits of the hash that place them, so rehashing never hashes a key again.
    std::string otable_bodies(const Type* t, const char* link = "static ", bool ext_only = false) {
        std::string lk(link);
        std::string inl_lk = lk == "static " ? "static inline " : lk;
        bool map = t->kind == TypeKind::map;
        bool ints = int_keys(t);
        const Type* k = table_key(t);
        auto key = [&](const std::string& slot) { return slot_key(t, slot); };
        auto mix = [&](const std::string& v) { return open_hash(t, v, false); };
        auto eq_look = [&](const std::string& slot) {
            return str_key(t) ? "cx_str_eq(cx_sv(" + key(slot) + "), k)" : equal(k, key(slot), "k", true);
        };
        auto eq_key = [&](const std::string& slot) {
            return str_key(t) ? "cx_str_eq(cx_sv(" + key(slot) + "), cx_sv(k))" : equal(k, key(slot), "k", true);
        };
        // A key that's there: its value is replaced, and the key given is dropped.
        auto replace = [&](const std::string& indent) {
            std::string r;
            if (map) {
                if (!is_copy(t->elem)) r += indent + drop_fn(t->elem) + "(&m->slots[pos].f1);\n";
                r += indent + "m->slots[pos].f1 = v;\n";
            }
            if (!is_copy(k)) r += indent + drop_fn(k) + "(&k);\n";
            return r;
        };
        const Type* slot = slot_type(t);
        std::string drop_all = is_copy(slot) ? std::string() : each_slot(t, "m->", "    ", "        " + drop_fn(slot) + "(&m->slots[i]);\n");
        auto drop_at = [&](const std::string& s, const std::string& indent) {
            return is_copy(slot) ? std::string() : indent + drop_fn(slot) + "(&" + s + ");\n";
        };
        auto names = otable_names(t);
        names.insert(names.begin(), {
            {"$params", map ? "$K k, $V v" : "$K k"}, {"$new", map ? "($S){ .f0 = k, .f1 = v }" : "k"}, {"$dropall", drop_all},
            {"$kpos", key("m->slots[pos]")}, {"$klast", key("m->slots[last]")}, {"$kold", key("old[i]")}, {"$knew", key("slots[pos]")},
            {"$mixk", mix("k")}, {"$mixc", mix("c")}, {"$mixold", mix(key("old[i]"))}, {"$replace12", replace("            ")},
            {"$replace16", replace("                ")}, {"$eqlook", eq_look("m->slots[pos]")}, {"$eqkey", eq_key("m->slots[pos]")},
            {"$ki", key("m->slots[i]")}, {"$mixw", mix("wkey[w]")}, {"$dropi", drop_at("m->slots[i]", "        ")},
            {"$dropn", drop_at("m->slots[m->n]", "            ")}, {"$dropout", drop_at("out", "        ")},
            {"$droppos", drop_at("m->slots[pos]", "        ")},
        });
        std::string tail = lk + R"(void $reserve($T* m, cx_usize c) {
    cx_oh_ready(&m->h);
    cx_u32 need = cx_oh_reserve_size(&m->h, c);
    if (need > m->n) $rehash(m, need);
}
)" + lk + R"(void $trim($T* m) {
    cx_oh_ready(&m->h);
    cx_u32 l = cx_oh_trim_size(&m->h);
    if (l) $rehash(m, l);
}
)";
        // Taking out marked keys as a loop over fastutil's table that calls its iterator's
        // `remove` does, giving the order that loop goes over the keys in (D173). Each slot is
        // tagged with its key's place in a loop over the table, which is what a mark is for. The
        // loop goes from the last slot to the first; taking a key out moves the keys after it in
        // its run back, as `$shift` does, without halving the table, and a key that comes back
        // past the end, from the first slots to the last, is one the loop has gone past, so it
        // goes on a list the loop goes over at the end, finding each by its hash, as fastutil's
        // iterator does. One taken out from there is taken out as `remove` does, halving the
        // table when it's a quarter full.
        std::string wrap_alloc = "                if (!wtag) {\n                    wtag = (cx_u32*)cx_alloc(count * sizeof(cx_u32));\n"
                                 "                    wkey = ($K*)cx_alloc(count * sizeof($K));\n";
        std::string wrap_free = "    if (wtag) {\n        cx_free(wtag, count * sizeof(cx_u32));\n        cx_free(wkey, count * sizeof($K));\n";
        std::string rmark_int = lk + R"(cx_usize* $rmark($T* m, const cx_bool* marks, cx_usize count, const char* at) {
    if (__builtin_expect(count != m->len, 0)) cx_panic_key_marks(count, m->len, at);
    if (!count) return 0;
    cx_usize* order = (cx_usize*)cx_alloc(count * sizeof(cx_usize));
    cx_u32* tags = (cx_u32*)cx_alloc((cx_usize)m->n * sizeof(cx_u32));
    cx_u32* wtag = 0;
    $K* wkey = 0;
    cx_usize seen = 0, next = m->zero, nw = 0;
    for (cx_u32 i = m->n; i-- > 0;)
        if ($ki != 0) tags[i] = (cx_u32)next++;
    if (m->zero) {
        order[seen++] = 0;
        if (marks[0]) {
$dropn            m->zero = 0;
            m->len--;
        }
    }
    for (cx_u32 i = m->n; i-- > 0 && seen < count;) {
        if ($ki == 0) continue;
        cx_u32 t = tags[i];
        order[seen++] = t;
        if (!marks[t]) continue;
$dropi        m->len--;
        for (cx_u32 pos = i;;) {
            cx_u32 last = pos;
            $K c;
            pos = (last + 1) & m->mask;
            for (;;) {
                c = $kpos;
                if (c == 0) break;
                cx_u32 slot = $mixc & m->mask;
                if (last <= pos ? last >= slot || slot > pos : last >= slot && slot > pos) break;
                pos = (pos + 1) & m->mask;
            }
            if (c == 0) {
                $klast = 0;
                break;
            }
            if (pos < last) {
)" + wrap_alloc + R"(                }
                wtag[nw] = tags[pos];
                wkey[nw++] = c;
            }
            m->slots[last] = m->slots[pos];
            tags[last] = tags[pos];
        }
    }
    cx_free(tags, (cx_usize)m->n * sizeof(cx_u32));
    for (cx_usize w = 0; w < nw; w++) {
        order[seen++] = wtag[w];
        if (!marks[wtag[w]]) continue;
        $S out;
        if (!$take(m, wkey[w], $mixw, &out)) continue;
$dropout    }
)" + wrap_free + R"(    }
    return order;
}
)";
        std::string rmark_other = lk + R"(cx_usize* $rmark($T* m, const cx_bool* marks, cx_usize count, const char* at) {
    if (__builtin_expect(count != m->len, 0)) cx_panic_key_marks(count, m->len, at);
    if (!count) return 0;
    cx_usize* order = (cx_usize*)cx_alloc(count * sizeof(cx_usize));
    cx_u32* tags = (cx_u32*)cx_alloc((cx_usize)m->n * sizeof(cx_u32));
    cx_u32* wtag = 0;
    cx_u32* whash = 0;
    $K* wkey = 0;
    cx_usize seen = 0, next = 0, nw = 0;
    for (cx_u32 i = m->n; i-- > 0;)
        if (m->hash[i]) tags[i] = (cx_u32)next++;
    for (cx_u32 i = m->n; i-- > 0 && seen < count;) {
        if (!m->hash[i]) continue;
        cx_u32 t = tags[i];
        order[seen++] = t;
        if (!marks[t]) continue;
$dropi        m->len--;
        for (cx_u32 pos = i;;) {
            cx_u32 last = pos, c;
            pos = (last + 1) & m->mask;
            for (;;) {
                c = m->hash[pos];
                if (c == 0) break;
                cx_u32 slot = c & m->mask;
                if (last <= pos ? last >= slot || slot > pos : last >= slot && slot > pos) break;
                pos = (pos + 1) & m->mask;
            }
            if (c == 0) {
                m->hash[last] = 0;
                break;
            }
            if (pos < last) {
)" + wrap_alloc + R"(                    whash = (cx_u32*)cx_alloc(count * sizeof(cx_u32));
                }
                wtag[nw] = tags[pos];
                whash[nw] = c;
                wkey[nw++] = $kpos;
            }
            m->hash[last] = c;
            m->slots[last] = m->slots[pos];
            tags[last] = tags[pos];
        }
    }
    cx_free(tags, (cx_usize)m->n * sizeof(cx_u32));
    for (cx_usize w = 0; w < nw; w++) {
        order[seen++] = wtag[w];
        if (!marks[wtag[w]]) continue;
        $K k = wkey[w];
        cx_u32 tag = whash[w], pos = tag & m->mask;
        while (!(m->hash[pos] == tag && $eqkey)) pos = (pos + 1) & m->mask;
$droppos        m->len--;
        $shift(m, pos);
        if (m->n > m->min_n && m->len < m->max_fill / 4 && m->n > 16) $rehash(m, m->n / 2);
    }
)" + wrap_free + R"(        cx_free(whash, count * sizeof(cx_u32));
    }
    return order;
}
)";
        // Taking a key out, then halving a table that's a quarter full.
        std::string shrink = "    if (m->n > m->min_n && m->len < m->max_fill / 4 && m->n > 16) $rehash(m, m->n / 2);\n    return 1;\n}\n";
        if (ints) {
            std::string find_src = lookup_attr(t) + R"(cx_i64 $find(const $T* m, $K k, cx_u32 h) {
    if (__builtin_expect(k == 0, 0)) return m->zero ? (cx_i64)m->n : -1;
    if (__builtin_expect(!m->slots, 0)) return -1;
    for (cx_u32 pos = h & m->mask;; pos = (pos + 1) & m->mask) {
        $K c = $kpos;
        if (c == 0) return -1;
        if (c == k) return pos;
    }
}
)";
            if (ext_only) return fill(find_src, names);
            return fill(find_src + lk + R"(__attribute__((noinline)) void $alloc($T* m) {
    cx_oh_ready(&m->h);
    cx_usize size = ((cx_usize)m->n + 1) * sizeof($S);
    m->slots = ($S*)cx_alloc(size);
    __builtin_memset(m->slots, 0, size);
}
)" + lk + R"(__attribute__((noinline)) void $rehash($T* m, cx_u32 nn) {
    cx_u32 mask = nn - 1;
    if (m->slots) {
        $S* old = m->slots;
        cx_usize size = ((cx_usize)nn + 1) * sizeof($S);
        $S* slots = ($S*)cx_alloc(size);
        __builtin_memset(slots, 0, size);
        cx_u32 i = m->n;
        for (cx_u32 j = m->len - m->zero; j-- != 0;) {
            do i--;
            while ($kold == 0);
            cx_u32 pos = $mixold & mask;
            while ($knew != 0) pos = (pos + 1) & mask;
            slots[pos] = old[i];
        }
        slots[nn] = old[m->n];
        cx_free(old, ((cx_usize)m->n + 1) * sizeof($S));
        m->slots = slots;
    }
    m->n = nn;
    m->mask = mask;
    m->max_fill = cx_oh_max_fill(nn, m->f);
}
)" + inl_lk + R"(void $put($T* m, $params) {
    if (__builtin_expect(!m->slots, 0)) $alloc(m);
    cx_u32 pos;
    if (__builtin_expect(k == 0, 0)) {
        pos = m->n;
        if (m->zero) {
$replace12            return;
        }
        m->zero = 1;
    } else {
        for (pos = $mixk & m->mask;; pos = (pos + 1) & m->mask) {
            $K c = $kpos;
            if (c == 0) break;
            if (c == k) {
$replace16                return;
            }
        }
    }
    m->slots[pos] = $new;
    if (__builtin_expect(m->len++ >= m->max_fill, 0)) $rehash(m, cx_oh_array_size((cx_u64)m->len + 1, m->f));
}
)" + lk + R"(void $shift($T* m, cx_u32 pos) {
    for (;;) {
        cx_u32 last = pos;
        pos = (last + 1) & m->mask;
        for (;;) {
            $K c = $kpos;
            if (c == 0) {
                $klast = 0;
                return;
            }
            cx_u32 slot = $mixc & m->mask;
            if (last <= pos ? last >= slot || slot > pos : last >= slot && slot > pos) break;
            pos = (pos + 1) & m->mask;
        }
        m->slots[last] = m->slots[pos];
    }
}
)" + inl_lk + R"(cx_bool $take($T* m, $K k, cx_u32 h, $S* out) {
    cx_i64 i = $find(m, k, h);
    if (i < 0) return 0;
    *out = m->slots[i];
    m->len--;
    if ((cx_u32)i == m->n) m->zero = 0;
    else $shift(m, (cx_u32)i);
)" + shrink + lk + R"(void $clear($T* m) {
    if (!m->len) return;
$dropall    m->len = 0;
    m->zero = 0;
    __builtin_memset(m->slots, 0, ((cx_usize)m->n + 1) * sizeof($S));
}
)" + rmark_int + tail, names);
        }
        std::string find_src = lookup_attr(t) + R"(cx_i64 $find(const $T* m, $KL k, cx_u32 h) {
    if (__builtin_expect(!m->slots, 0)) return -1;
    cx_u32 tag = cx_oh_tag(h);
    for (cx_u32 pos = h & m->mask;; pos = (pos + 1) & m->mask) {
        cx_u32 c = m->hash[pos];
        if (c == 0) return -1;
        if (c == tag && $eqlook) return pos;
    }
}
)";
        if (ext_only) return fill(find_src, names);
        return fill(find_src + lk + R"(__attribute__((noinline)) void $alloc($T* m) {
    cx_oh_ready(&m->h);
    cx_usize size = ((cx_usize)m->n + 1) * sizeof($S);
    m->slots = ($S*)cx_alloc(size);
    m->hash = (cx_u32*)cx_alloc((cx_usize)m->n * sizeof(cx_u32));
    __builtin_memset(m->hash, 0, (cx_usize)m->n * sizeof(cx_u32));
}
)" + lk + R"(__attribute__((noinline)) void $rehash($T* m, cx_u32 nn) {
    cx_u32 mask = nn - 1;
    if (m->slots) {
        $S* old = m->slots;
        cx_u32* oh = m->hash;
        cx_usize size = ((cx_usize)nn + 1) * sizeof($S);
        $S* slots = ($S*)cx_alloc(size);
        cx_u32* hash = (cx_u32*)cx_alloc((cx_usize)nn * sizeof(cx_u32));
        __builtin_memset(hash, 0, (cx_usize)nn * sizeof(cx_u32));
        cx_u32 i = m->n;
        for (cx_u32 j = m->len; j-- != 0;) {
            do i--;
            while (!oh[i]);
            cx_u32 pos = oh[i] & mask;
            while (hash[pos]) pos = (pos + 1) & mask;
            hash[pos] = oh[i];
            slots[pos] = old[i];
        }
        cx_free(old, ((cx_usize)m->n + 1) * sizeof($S));
        cx_free(oh, (cx_usize)m->n * sizeof(cx_u32));
        m->slots = slots;
        m->hash = hash;
    }
    m->n = nn;
    m->mask = mask;
    m->max_fill = cx_oh_max_fill(nn, m->f);
}
)" + inl_lk + R"(void $put($T* m, $params) {
    if (__builtin_expect(!m->slots, 0)) $alloc(m);
    cx_u32 h = $mixk, tag = cx_oh_tag(h), pos;
    for (pos = h & m->mask;; pos = (pos + 1) & m->mask) {
        cx_u32 c = m->hash[pos];
        if (c == 0) break;
        if (c == tag && $eqkey) {
$replace16                return;
        }
    }
    m->hash[pos] = tag;
    m->slots[pos] = $new;
    if (__builtin_expect(m->len++ >= m->max_fill, 0)) $rehash(m, cx_oh_array_size((cx_u64)m->len + 1, m->f));
}
)" + lk + R"(void $shift($T* m, cx_u32 pos) {
    for (;;) {
        cx_u32 last = pos, c;
        pos = (last + 1) & m->mask;
        for (;;) {
            c = m->hash[pos];
            if (c == 0) {
                m->hash[last] = 0;
                return;
            }
            cx_u32 slot = c & m->mask;
            if (last <= pos ? last >= slot || slot > pos : last >= slot && slot > pos) break;
            pos = (pos + 1) & m->mask;
        }
        m->hash[last] = c;
        m->slots[last] = m->slots[pos];
    }
}
)" + inl_lk + R"(cx_bool $take($T* m, $KL k, cx_u32 h, $S* out) {
    cx_i64 i = $find(m, k, h);
    if (i < 0) return 0;
    *out = m->slots[i];
    m->len--;
    $shift(m, (cx_u32)i);
)" + shrink + lk + R"(void $clear($T* m) {
    if (!m->len) return;
$dropall    m->len = 0;
    __builtin_memset(m->hash, 0, (cx_usize)m->n * sizeof(cx_u32));
}
)" + rmark_other + tail, names);
    }

    // `m.insert(k, v)` and the rest, on a fastutil table.
    std::string otable_method(Expr* e) {
        Expr* recv = e->callee->lhs;
        Type* t = recv->type;
        bool map = t->kind == TypeKind::map;
        Type* k = table_key(t);
        std::string tc = ctype(t), p = tmp(), key = tmp(), i = tmp();
        std::string head = "({ " + tc + "* " + p + " = " + address(recv) + "; ";
        std::string view = "({ const " + tc + "* " + p + " = " + address(recv) + "; ";
        if (late_receiver(e, p, head)) view = head;
        auto look = [&](Expr* a) { return lookup_ctype(t) + " " + key + " = " + lookup_value(a, t) + "; "; };
        auto found = [&](Expr* a) -> std::string {
            return InOrder() << look(a) << "cx_i64 " << i << " = " << table_fn("find", t) << "(" << p << ", " << key << ", " << lookup_hash(t, key, a) << "); ";
        };
        switch (e->bmethod) {
            case BMethod::len: return "((cx_usize)(" + expr(recv) + ").len)";
            case BMethod::is_empty: return "((" + expr(recv) + ").len == 0)";
            case BMethod::insert: {
                HeldKey hk = held_key(e->args[0].value, k, map ? e->args[1].value : nullptr, key);
                std::string s = head + hk.first;
                if (!map) return s + table_fn("put", t) + "(" + p + ", " + key + "); })";
                std::string v = tmp();
                return s + ctype(t->elem) + " " + v + " = " + value(e->args[1].value, t->elem) + "; " + hk.then + table_fn("put", t) + "(" +
                       p + ", " + key + ", " + v + "); })";
            }
            case BMethod::contains: return view + found(e->args[0].value) + i + " >= 0; })";
            case BMethod::get: {
                std::string o = ctype(e->type);
                return view + found(e->args[0].value) + i + " < 0 ? (" + o + ")" + zeros(e->type) + " : " +
                       opt_some_init(e->type, o, p + "->slots[" + i + "].f1") + "; })";
            }
            case BMethod::remove: {
                // The slot comes out whole, since taking a key out moves others into its place.
                std::string sl = tmp();
                std::string s = InOrder() << head << look(e->args[0].value) << ctype(slot_type(t)) << " " << sl << "; cx_bool " << i << " = " <<
                                table_fn("take", t) << "(" << p << ", " << key << ", " << lookup_hash(t, key, e->args[0].value) << ", &" << sl << "); ";
                std::string drop_key = is_copy(k) ? std::string() : drop_fn(k) + "(&" + slot_key(t, sl) + "); ";
                if (!map) return s + "if (" + i + ") { " + drop_key + "} })";
                std::string o = ctype(e->type), r = tmp();
                return s + o + " " + r + " = " + zeros(e->type) + "; if (" + i + ") { " + r + ".v = " + sl + ".f1; " + opt_mark_has(e->type, r) + drop_key + "} " +
                       r + "; })";
            }
            case BMethod::clear: return table_fn("clear", t) + "(" + address(recv) + ")";
            case BMethod::reserve:
                return head + "cx_usize " + key + " = " + value(e->args[0].value, e->args[0].value->type) + "; " + table_fn("reserve", t) +
                       "(" + p + ", " + key + "); })";
            case BMethod::trim: return table_fn("trim", t) + "(" + address(recv) + ")";
            case BMethod::remove_marked: {
                // The order the loop went over the keys in, as their places in a loop over the table.
                Type* mt = e->args[0].value->type;
                std::string v = tmp(), r = tmp();
                return head + ctype(mt) + " " + v + " = " + value(e->args[0].value, mt) + "; " + ctype(e->type) + " " + r + " = " + zeros(e->type) + "; " +
                       r + ".ptr = " + table_fn("rmark", t) + "(" + p + ", " + v + ".ptr, " + v + ".len, " + location(e->span) + "); " + r +
                       ".len = " + r + ".cap = " + v + ".len; " + r + "; })";
            }
            default: return "0";
        }
    }

    // `m.insert(k, v)` and the rest. The receiver is found first, then the arguments, in order.
    std::string table_method(Expr* e) {
        Expr* recv = e->callee->lhs;
        Type* t = recv->type;
        if (t->table == TableKind::sorted) return sorted_method(e);
        if (t->table == TableKind::fastutil) return otable_method(e);
        if (t->table == TableKind::java) return jtable_method(e);
        bool map = t->kind == TypeKind::map;
        Type* k = table_key(t);
        std::string tc = ctype(t), p = tmp(), key = tmp(), i = tmp();
        std::string head = "({ " + tc + "* " + p + " = " + address(recv) + "; ";
        std::string view = "({ const " + tc + "* " + p + " = " + address(recv) + "; ";
        if (late_receiver(e, p, head)) view = head;
        auto found = [&](Expr* a) -> std::string {
            return InOrder() << lookup_ctype(t) << " " << key << " = " << lookup_value(a, t) << "; cx_usize " << i << " = " << table_fn("find", t) << "(" << p <<
                   ", " << key << ", " << lookup_hash(t, key, a) << "); ";
        };
        std::string slot = own_slot(t, p + "->", i);
        // A linked table's key comes off its list first (D109).
        std::string erase = (t->table == TableKind::linked ? "cx_lk_unlink(" + links(p + "->") + ", " + i + "); " : std::string()) + p +
                            "->growth += cx_table_erase(" + p + "->ctrl, " + p + "->mask, " + i + "); " + p + "->len--; ";
        // The key `a` that goes in, before the value `later`. A String key that's `x.copy()` goes
        // in as a view of `x`, which the table copies into its slot as it takes it: a short key
        // has no buffer made and freed (CLX-316). Only where nothing between can change `x`: a
        // set's key, or a map's whose value has no effects.
        auto key_in = [&](Expr* a, Expr* later) {
            bool copied = skey(t) && a->kind == ExprKind::call && a->call == CallKind::builtin_method && a->bmethod == BMethod::copy &&
                          a->callee->lhs->type->kind == TypeKind::string && !effects(later);
            if (!copied) return held_key(a, k, later, key);
            return HeldKey{"cx_String " + key + " = cx_str_view(cx_sv(*" + address(a->callee->lhs) + ")); ", std::string()};
        };
        switch (e->bmethod) {
            // A linked table's counts are `cx_u32`s.
            case BMethod::len: return "((cx_usize)(" + expr(recv) + ").len)";
            case BMethod::is_empty: return "((" + expr(recv) + ").len == 0)";
            case BMethod::capacity: return view + "(cx_usize)" + p + "->len + " + p + "->growth; })";
            case BMethod::insert: {
                HeldKey hk = key_in(e->args[0].value, map ? e->args[1].value : nullptr);
                std::string s = head + hk.first;
                if (!map) return s + table_fn("put", t) + "(" + p + ", " + key + "); })";
                std::string v = tmp();
                return s + ctype(t->elem) + " " + v + " = " + value(e->args[1].value, t->elem) + "; " + hk.then + table_fn("put", t) + "(" +
                       p + ", " + key + ", " + v + "); })";
            }
            case BMethod::contains: return view + found(e->args[0].value) + i + " != CX_NOT_FOUND; })";
            case BMethod::get: {
                std::string o = ctype(e->type);
                return view + found(e->args[0].value) + i + " == CX_NOT_FOUND ? (" + o + ")" + zeros(e->type) + " : " +
                       opt_some_init(e->type, o, slot + ".f1") + "; })";
            }
            case BMethod::remove: {
                std::string s = head + found(e->args[0].value);
                std::string drop_key = skey(t)     ? "cx_drop_skey(&" + slot_key(t, slot) + "); "
                                       : is_copy(k) ? std::string()
                                                    : drop_fn(k) + "(&" + slot_key(t, slot) + "); ";
                if (!map) return s + "if (" + i + " != CX_NOT_FOUND) { " + drop_key + erase + "} })";
                std::string o = ctype(e->type), r = tmp();
                return s + o + " " + r + " = " + zeros(e->type) + "; if (" + i + " != CX_NOT_FOUND) { " + r + ".v = " + slot + ".f1; " +
                       opt_mark_has(e->type, r) + drop_key + erase + "} " + r + "; })";
            }
            case BMethod::clear: return table_fn("clear", t) + "(" + address(recv) + ")";
            case BMethod::reserve:
                return head + "cx_usize " + key + " = " + value(e->args[0].value, e->args[0].value->type) + "; " + table_fn("reserve", t) +
                       "(" + p + ", " + key + "); })";
            // A linked table's ends (D109).
            case BMethod::first: case BMethod::last: {
                std::string o = ctype(e->type), at = tmp();
                return view + "cx_u32 " + at + " = cx_lk_end(" + p + "->ctrl, " + p + "->mask, " +
                       (e->bmethod == BMethod::first ? "1" : "0") + "); " + at + " ? " +
                       opt_some_init(e->type, o, key_value(t, slot_key(t, own_slot(t, p + "->", at + " - 1")))) + " : (" + o + ")" + zeros(e->type) + "; })";
            }
            case BMethod::pop_first: case BMethod::pop_last: {
                // A String key comes out as a string of its own (CLX-316).
                std::string o = ctype(e->type), r = tmp();
                std::string taken = !skey(t) ? slot
                                    : map    ? "(" + ctype(t->entry) + "){ .f0 = cx_skey_take(&" + slot + ".f0), .f1 = " + slot + ".f1 }"
                                             : "cx_skey_take(&" + slot + ")";
                return head + o + " " + r + " = " + zeros(e->type) + "; cx_usize " + i + " = (cx_usize)cx_lk_end(" + p + "->ctrl, " + p + "->mask, " +
                       (e->bmethod == BMethod::pop_first ? "1" : "0") + ") - 1; if (" + i + " != CX_NOT_FOUND) { " + r + ".v = " + taken +
                       "; " + opt_mark_has(e->type, r) + erase + "} " + r + "; })";
            }
            case BMethod::move_to_first: case BMethod::move_to_last: {
                std::string r = tmp();
                return head + found(e->args[0].value) + "cx_bool " + r + " = " + i + " != CX_NOT_FOUND; if (" + r + ") cx_lk_move(" +
                       links(p + "->") + ", " + i + ", " + (e->bmethod == BMethod::move_to_first ? "1" : "0") + "); " + r + "; })";
            }
            case BMethod::insert_first: case BMethod::insert_last: {
                std::string front = e->bmethod == BMethod::insert_first ? "1" : "0";
                HeldKey hk = key_in(e->args[0].value, map ? e->args[1].value : nullptr);
                std::string s = head + hk.first;
                if (!map) return s + table_fn("putend", t) + "(" + p + ", " + key + ", " + front + "); })";
                std::string v = tmp();
                return s + ctype(t->elem) + " " + v + " = " + value(e->args[1].value, t->elem) + "; " + hk.then + table_fn("putend", t) +
                       "(" + p + ", " + key + ", " + v + ", " + front + "); })";
            }
            default: return "0";
        }
    }


    // Two values are equal when everything they hold is, in order. An enum's also have the same
    // variant, and a list's the same length.
    std::string eq_body(const Type* t) {
        const std::string A = "(*a)", B = "(*b)";
        if (Item* h = hand(t, prop_equal)) return "    return " + call_hand(h, {A, B}) + ";\n";
        auto all = [&](const Parts& parts) {
            std::string s;
            for (const auto& [m, x] : parts) {
                if (!s.empty()) s += "\n        && ";
                s += equal(x, A + m, B + m, true);
            }
            return s.empty() ? std::string("1") : s;
        };
        switch (t->kind) {
            case TypeKind::struct_: {
                if (is_panic_type(t)) {
                    std::string s;
                    for (std::uint32_t i = 0; i < t->item->fields.size(); i++) {
                        if (i == prog_.panic_raw_field) continue;
                        if (!s.empty()) s += " && ";
                        if (i == prog_.panic_trace_field) {
                            s += equal(t->item->fields[i].resolved,
                                       "(*cx_panic_trace_read(&" + A + ".trace, " + A + ".raw_trace))",
                                       "(*cx_panic_trace_read(&" + B + ".trace, " + B + ".raw_trace))", true);
                        } else {
                            std::string m = member(t, i);
                            s += equal(t->item->fields[i].resolved, A + m, B + m, true);
                        }
                    }
                    return "    return " + s + ";\n";
                }
                Parts parts;
                for (std::uint32_t i = 0; i < t->item->fields.size(); i++) parts.push_back({member(t, i), t->item->fields[i].resolved});
                return "    return " + all(parts) + ";\n";
            }
            case TypeKind::tuple: {
                Parts parts;
                for (std::uint32_t i = 0; i < t->elems.size(); i++) parts.push_back({member(t, i), t->elems[i]});
                return "    return " + all(parts) + ";\n";
            }
            case TypeKind::optional:
                if (is_niche_opt(t)) {
                    return "    return (" + A + ".v.ptr != 0) == (" + B + ".v.ptr != 0) && (!" + A + ".v.ptr || " +
                           equal(t->elem, A + ".v", B + ".v", true) + ");\n";
                }
                return "    return " + A + ".has == " + B + ".has && (!" + A + ".has || " +
                       equal(t->elem, A + ".v", B + ".v", true) + ");\n";
            case TypeKind::array:
                return "    for (cx_usize i = 0; i < " + std::to_string(t->length) + "; i++) {\n        if (!" +
                       equal(t->elem, A + ".v[i]", B + ".v[i]", true) + ") return 0;\n    }\n    return 1;\n";
            case TypeKind::list:
                if (is_single_ptr_box(t)) {
                    // Two that share their value, as a `Shared` and its copy do, are equal without
                    // a look, unless the value can be unequal to itself.
                    std::unordered_set<const Type*> seen;
                    std::string same = self_equal(t->elem, seen) ? "    if (" + A + ".ptr == " + B + ".ptr) return 1;\n" : "";
                    return same + "    if (!" + A + ".ptr || !" + B + ".ptr) return " + A + ".ptr == " + B +
                           ".ptr;\n    return " + equal(t->elem, A + ".ptr[0]", B + ".ptr[0]", true) + ";\n";
                }
                return "    if (" + A + ".len != " + B + ".len) return 0;\n    for (cx_usize i = 0; i < " + A +
                       ".len; i++) {\n        if (!" + equal(t->elem, A + ".ptr[i]", B + ".ptr[i]", true) +
                       ") return 0;\n    }\n    return 1;\n";
            case TypeKind::slot_map:
                // The same handles reach equal values: as many values, and each of `a`'s at the
                // same slot and generation in `b`.
                return "    if (" + A + ".count != " + B + ".count) return 0;\n    for (cx_usize i = 0; i < " + A +
                       ".len; i++) {\n        if (!(" + A + ".ptr[i].gen & 1)) "
                       "continue;\n        if (i >= " + B + ".len || " + B + ".ptr[i].gen != " + A + ".ptr[i].gen || !" +
                       equal(t->elem, A + ".ptr[i].v", B + ".ptr[i].v", true) + ") return 0;\n    }\n    return 1;\n";
            case TypeKind::deque:
                // In order from each one's first element, wherever that is in its ring.
                return "    if (" + A + ".len != " + B + ".len) return 0;\n    for (cx_usize i = 0, j = " + A +
                       ".head, k = " + B + ".head; i < " + A + ".len; i++, j = j + 1 == " + A + ".cap ? 0 : j + 1, "
                       "k = k + 1 == " + B + ".cap ? 0 : k + 1) {\n        if (!" +
                       equal(t->elem, A + ".ptr[j]", B + ".ptr[k]", true) + ") return 0;\n    }\n    return 1;\n";
            case TypeKind::map:
            case TypeKind::set: {
                if (t->table == TableKind::sorted) {
                    // Both in key order, so side by side.
                    std::string lf = sorted_leaf(t);
                    std::string body = "        if (j == y->n) {\n            y = y->next;\n            j = 0;\n        }\n        if (!" +
                                       equal(table_key(t), "cx_l->k[i]", "y->k[j]", true) + ") return 0;\n";
                    if (t->kind == TypeKind::map)
                        body += "        if (!" + equal(t->elem, "cx_l->v[i]", "y->v[j]", true) + ") return 0;\n";
                    body += "        j++;\n";
                    return "    if (" + A + ".len != " + B + ".len) return 0;\n    const " + lf + "* y = (const " + lf +
                           "*)" + B + ".first;\n    cx_u32 j = 0;\n" + each_sorted(t, A + ".", "    ", body) + "    return 1;\n";
                }
                if (t->table == TableKind::fastutil) {
                    // A slot's hash word places it in any table, so it isn't worked out again.
                    std::string key = slot_key(t, A + ".slots[i]");
                    std::string h = int_keys(t) ? open_hash(t, key, false) : A + ".hash[i]";
                    std::string body = "        cx_i64 j = " + table_fn("find", t) + "(b, " + as_lookup(t, key) + ", " + h +
                                       ");\n        if (j < 0) return 0;\n";
                    if (t->kind == TypeKind::map) {
                        body += "        if (!" + equal(t->elem, A + ".slots[i].f1", B + ".slots[j].f1", true) + ") return 0;\n";
                    }
                    return "    if (" + A + ".len != " + B + ".len) return 0;\n" + each_slot(t, A + ".", "    ", body) +
                           "    return 1;\n";
                }
                if (t->table == TableKind::java) {
                    // A node keeps its key's hash, so it isn't worked out again.
                    std::string key = slot_key(t, A + ".nodes[i].v");
                    std::string same_key = equal(table_key(t), key, slot_key(t, B + ".nodes[i].v"), true);
                    std::string body = "        cx_i32 j;\n        if (!" + B + ".spare && (cx_u32)i < " + B +
                                       ".used && " + B + ".nodes[i].hash == " + A + ".nodes[i].hash && " + same_key +
                                       ") j = (cx_i32)i;\n        else j = " + table_fn("find", t) + "(b, " + as_lookup(t, key) +
                                       ", " + A + ".nodes[i].hash);\n        if (j < 0) return 0;\n";
                    if (t->kind == TypeKind::map) {
                        body += "        if (!" + equal(t->elem, A + ".nodes[i].v.f1", B + ".nodes[j].v.f1", true) + ") return 0;\n";
                    }
                    return "    if (" + A + ".len != " + B + ".len) return 0;\n" + each_slot_unordered(t, A + ".", "    ", body) +
                           "    return 1;\n";
                }
                // The same keys, each with an equal value, whatever order they're in.
                std::string key = slot_key(t, own_slot(t, A + ".", "i"));
                std::string body = "        cx_usize j = " + table_fn("find", t) + "(b, " + key_lookup(t, key) + ", " + key_hash(t, key) +
                                   ");\n        if (j == CX_NOT_FOUND) return 0;\n";
                if (t->kind == TypeKind::map) {
                    body += "        if (!" + equal(t->elem, own_slot(t, A + ".", "i") + ".f1", own_slot(t, B + ".", "j") + ".f1", true) +
                            ") return 0;\n";
                }
                return "    if (" + A + ".len != " + B + ".len) return 0;\n" + each_full(A + ".", "    ", body) + "    return 1;\n";
            }
            default: {
                std::string s = "    if (" + A + ".tag != " + B + ".tag) return 0;\n    switch (" + A + ".tag) {\n";
                const Slice<VariantDecl>& vs = t->item->variants;
                for (std::uint32_t i = 0; i < vs.size(); i++) {
                    if (vs[i].types.empty()) continue;
                    Parts parts;
                    for (std::size_t k = 0; k < vs[i].types.size(); k++) {
                        parts.push_back({".u.v" + std::to_string(i) + "." + variant_field(t, i, k), vs[i].types[k]});
                    }
                    s += "        case " + int_const(t->repr, vs[i].tag) + ": return " + all(parts) + ";\n";
                }
                return s + "    }\n    return 1;\n";
            }
        }
    }

    // How the derived `Display` writes a value: a struct as its literal, `Point { x: 1, y: 2 }`, a
    // variant as it's built, `Circle(1.0)`, a tuple as `(1, 2)`, an array or a list as `[1, 2]`,
    // and an optional as `some(1)` or `none`. Text inside appears without quotes, as in a list.
    std::string show_body(const Type* t) {
        if (Item* h = hand(t, prop_display)) return "    " + call_hand(h, {"v"}) + ";\n";
        auto print = [&](const std::string& s) { return "    cx_print_str(" + str_const(s) + ");\n"; };
        // `open`, then each part, labelled with its name if it has one, then `close`. The text
        // between two parts is written in one go.
        auto list = [&](const Parts& parts, const std::vector<std::string>& names, const std::string& open,
                        const std::string& close) {
            std::string s, text = open;
            for (std::size_t i = 0; i < parts.size(); i++) {
                text += (i ? ", " : "") + (names.empty() ? std::string() : names[i] + ": ");
                s += print(text) + "    " + show_value(parts[i].second, "v" + parts[i].first) + "\n";
                text.clear();
            }
            return s + print(text + close);
        };
        switch (t->kind) {
            case TypeKind::struct_: {
                Parts parts;
                std::vector<std::string> names;
                for (std::uint32_t i = 0; i < t->item->fields.size(); i++) {
                    parts.push_back({member(t, i), t->item->fields[i].resolved});
                    names.push_back(std::string(text(t->item->fields[i].name)));
                }
                if (parts.empty()) return print(item_name(t) + " {}");
                return list(parts, names, item_name(t) + " { ", " }");
            }
            case TypeKind::tuple: {
                Parts parts;
                for (std::uint32_t i = 0; i < t->elems.size(); i++) parts.push_back({member(t, i), t->elems[i]});
                return list(parts, {}, "(", ")");
            }
            case TypeKind::optional:
                if (is_niche_opt(t)) {
                    return "    if (!v.v.ptr) {\n    " + print("none") + "        return;\n    }\n" + print("some(") + "    " +
                           show_value(t->elem, "v.v") + "\n" + print(")");
                }
                return "    if (!v.has) {\n    " + print("none") + "        return;\n    }\n" + print("some(") + "    " +
                       show_value(t->elem, "v.v") + "\n" + print(")");
            case TypeKind::map:
            case TypeKind::set: {
                if (t->table == TableKind::sorted) {
                    std::string body = "        if (!first) cx_print_str(" + str_const(", ") + ");\n        first = 0;\n        " +
                                       show_value(table_key(t), "cx_l->k[i]") + "\n";
                    if (t->kind == TypeKind::map) {
                        body += "        cx_print_str(" + str_const(": ") + ");\n        " + show_value(t->elem, "cx_l->v[i]") + "\n";
                    }
                    return print("{") + "    cx_bool first = 1;\n" + each_sorted(t, "v.", "    ", body) + print("}");
                }
                // `{a: 1, b: 2}` and `{1, 2}`, in the order a loop goes.
                std::string at = slot_at(t, "v.", "i");
                std::string body = "        if (!first) cx_print_str(" + str_const(", ") + ");\n        first = 0;\n        " +
                                   show_value(table_key(t), key_value(t, slot_key(t, at))) + "\n";
                if (t->kind == TypeKind::map) {
                    body += "        cx_print_str(" + str_const(": ") + ");\n        " + show_value(t->elem, at + ".f1") + "\n";
                }
                return print("{") + "    cx_bool first = 1;\n" + (t->table == TableKind::java ? each_java_ordered(t, "v.", "    ", body) : each_slot(t, "v.", "    ", body)) +
                       print("}");
            }
            case TypeKind::array:
            case TypeKind::list: {
                if (is_single_ptr_box(t)) return "    " + show_value(t->elem, "v.ptr[0]") + "\n";
                std::string n = t->kind == TypeKind::array ? std::to_string(t->length) : "v.len";
                std::string at = t->kind == TypeKind::array ? "v.v[i]" : "v.ptr[i]";
                return print("[") + "    for (cx_usize i = 0; i < " + n + "; i++) {\n        if (i) cx_print_str(" +
                       str_const(", ") + ");\n        " + show_value(t->elem, at) + "\n    }\n" + print("]");
            }
            case TypeKind::slot_map:
                // `{Handle(0, 1): a, Handle(2, 3): b}`, a map of handles to values, in slot order.
                return print("{") + "    cx_bool first = 1;\n    for (cx_usize i = 0; i < v.len; i++) {\n        if (!(v.ptr[i].gen & 1)) continue;\n"
                       "        if (!first) cx_print_str(" + str_const(", ") + ");\n        first = 0;\n        cx_print_handle((cx_handle){(cx_u32)i, "
                       "v.ptr[i].gen});\n        cx_print_str(" + str_const(": ") + ");\n        " + show_value(t->elem, "v.ptr[i].v") +
                       "\n    }\n" + print("}");
            case TypeKind::deque:
                // `[1, 2]`, from the first element, as Java's `ArrayDeque` prints.
                return print("[") + "    for (cx_usize i = 0, j = v.head; i < v.len; i++, j = j + 1 == v.cap ? 0 : j + 1) {\n        if (i) cx_print_str(" +
                       str_const(", ") + ");\n        " + show_value(t->elem, "v.ptr[j]") + "\n    }\n" + print("]");
            default: {
                std::string s = "    switch (v.tag) {\n";
                const Slice<VariantDecl>& vs = t->item->variants;
                for (std::uint32_t i = 0; i < vs.size(); i++) {
                    const VariantDecl& vd = vs[i];
                    std::string name(text(vd.name));
                    s += "    case " + int_const(t->repr, vd.tag) + ":\n";
                    std::string body;
                    if (vd.types.empty()) {
                        body = print(name);
                    } else {
                        Parts parts;
                        std::vector<std::string> names;
                        for (std::size_t k = 0; k < vd.types.size(); k++) {
                            parts.push_back({".u.v" + std::to_string(i) + "." + variant_field(t, i, k), vd.types[k]});
                            if (vd.has_fields) names.push_back(std::string(text(vd.fields[k].name)));
                        }
                        body = vd.has_fields ? list(parts, names, name + " { ", " }") : list(parts, {}, name + "(", ")");
                    }
                    // One step further in, inside the case.
                    for (std::size_t at = 0; at < body.size();) {
                        std::size_t end = body.find('\n', at);
                        s += "    " + body.substr(at, end - at + 1);
                        at = end + 1;
                    }
                    s += "        break;\n";
                }
                return s + "    }\n";
            }
        }
    }

    // The bytes before a `Shared`'s value, which hold the count of its owners, as many as keep the
    // value aligned.
    const char* shared_head(const Type* elem) const { return type_align(elem) > 16 ? "32" : "16"; }

    std::string drop_fn(const Type* t) const {
        (void)ctype(t);
        if (uses_) uses_->add_drop(t);
        if (drops_messages(t)) return "cx_drop_Receiver_" + part(t->elem);
        return "cx_drop_" + part(t);
    }
    // In the C a contract is checked on, a receiver's drop has a function of its own that shows what
    // the runtime calls: the last receiver drops the messages nobody took.
    bool drops_messages(const Type* t) const { return lowering_ && t->kind == TypeKind::receiver && !is_copy(t->elem); }
    std::string copy_fn(const Type* t) const {
        (void)ctype(t);
        if (t->kind == TypeKind::string) return "cx_copy_String_fast";
        if (uses_) uses_->add_copy(t);
        return "cx_copy_" + part(t);
    }
    std::string show_fn(const Type* t) const {
        (void)ctype(t);
        if (uses_) uses_->add_show(t);
        return "cx_show_" + part(t);
    }

    std::string eq_fn(const Type* t) const {
        (void)ctype(t);
        if (uses_) uses_->add_eq(t);
        return "cx_eq_" + part(t);
    }

    // Whether comparing, showing or hashing the type takes a function of its own: it writes its
    // own, or it holds other values.
    bool eq_glue(const Type* t) const { return has_glue(t) || hand(t, prop_equal); }
    bool show_glue(const Type* t) const { return has_glue(t) || hand(t, prop_display); }
    bool hash_glue(const Type* t) const { return has_glue(t) || hand(t, prop_hash); }

    static bool has_glue(const Type* t) {
        switch (t->kind) {
            case TypeKind::struct_: case TypeKind::tuple: case TypeKind::array: case TypeKind::list:
            case TypeKind::optional: case TypeKind::deque: case TypeKind::map: case TypeKind::set: case TypeKind::slot_map: return true;
            case TypeKind::enum_: return t->has_data;
            default: return false;
        }
    }

    // The types a value of type `t` holds directly.
    static std::vector<const Type*> held(const Type* t) {
        std::vector<const Type*> out;
        switch (t->kind) {
            case TypeKind::struct_: for (const FieldDecl& f : t->item->fields) out.push_back(f.resolved); break;
            case TypeKind::enum_:
                for (const VariantDecl& v : t->item->variants) out.insert(out.end(), v.types.begin(), v.types.end());
                break;
            case TypeKind::tuple: out.assign(t->elems.begin(), t->elems.end()); break;
            case TypeKind::array: case TypeKind::list: case TypeKind::deque: case TypeKind::optional: case TypeKind::set:
            case TypeKind::slot_map: out.push_back(t->elem); break;
            case TypeKind::map:
                out.push_back(t->key);
                out.push_back(t->elem);
                break;
            default: break;
        }
        return out;
    }

    // A struct's or enum's name as Calx code writes it, without a generic type's arguments.
    std::string item_name(const Type* t) const { return std::string(text((t->generic ? t->generic : t->item)->name)); }

    // C that's true when the value `at` has a bit set in one of its fields, so a padding byte
    // doesn't count: structs, tuples and data enums field by field, and other types directly or
    // byte by byte.
    std::string any_set(const Type* t, const std::string& at) {
        switch (t->kind) {
            case TypeKind::int_: case TypeKind::float_: case TypeKind::bool_: case TypeKind::char_: case TypeKind::rune:
            case TypeKind::pointer: case TypeKind::fn_: return "(" + at + " != 0)";
            case TypeKind::enum_:
                if (!t->has_data) return "(" + at + " != 0)";
                if (t->item) {
                    std::string s = "(" + at + ".tag != 0)";
                    const Slice<VariantDecl>& vs = t->item->variants;
                    for (std::uint32_t i = 0; i < vs.size(); i++) {
                        if (vs[i].types.empty()) continue;
                        std::string fields;
                        for (std::size_t k = 0; k < vs[i].types.size(); k++) {
                            std::string f = at + ".u.v" + std::to_string(i) + "." + variant_field(t, i, k);
                            fields += (fields.empty() ? "" : " || ") + any_set(vs[i].types[k], f);
                        }
                        s += " || ((" + at + ".tag == " + int_const(t->repr, vs[i].tag) + ") && (" + fields + "))";
                    }
                    return "(" + s + ")";
                }
                break;
            case TypeKind::struct_: {
                std::string s;
                for (const FieldDecl& f : t->item->fields) s += (s.empty() ? "" : " || ") + any_set(f.resolved, at + "." + ident(f.name));
                return s.empty() ? "0" : "(" + s + ")";
            }
            case TypeKind::tuple: {
                std::string s;
                for (std::size_t i = 0; i < t->elems.size(); i++) {
                    s += (s.empty() ? "" : " || ") + any_set(t->elems[i], at + ".f" + std::to_string(i));
                }
                return "(" + s + ")";
            }
            case TypeKind::optional: return "(" + opt_has(t, at) + ")";
            default: break;
        }
        return "({ const cx_u8* cx_b = (const cx_u8*)&" + at + "; cx_u8 cx_any = 0; for (cx_usize cx_i = 0; cx_i < sizeof(" + at +
               "); cx_i++) cx_any |= cx_b[cx_i]; cx_any != 0; })";
    }

    // Whether dropping a value of type `t` can do more than free memory, so that it matters which
    // thread does it, and when: its own `drop`, an end of a queue, or a type that's not known here.
    static bool drop_tells(const Type* t) {
        std::unordered_set<const Type*> seen;
        return drop_tells(t, seen);
    }
    static bool drop_tells(const Type* t, std::unordered_set<const Type*>& seen) {
        if (is_copy(t) || !seen.insert(t).second) return false;
        switch (t->kind) {
            case TypeKind::string: case TypeKind::arena: return false;
            case TypeKind::struct_:
                if (t->item->drop_fn) return true;
                break;
            case TypeKind::list: case TypeKind::deque: case TypeKind::map: case TypeKind::set: case TypeKind::slot_map:
            case TypeKind::array: case TypeKind::enum_: case TypeKind::optional: case TypeKind::tuple: break;
            default: return true;
        }
        for (const Type* x : held(t)) {
            if (drop_tells(x, seen)) return true;
        }
        return false;
    }

    // Frees what the value at `p` owns.
    std::string drop_body(const Type* t) {
        std::string s;
        auto part_drop = [&](const Type* x, const std::string& at) {
            if (!is_copy(x)) s += "    " + drop_fn(x) + "(&" + at + ");\n";
        };
        switch (t->kind) {
            case TypeKind::list:
                if (t->arena_list) {
                    s += "    (void)p;\n";
                    break;
                }
                if (t->shared) {
                    // The count of its owners is the CX_SHARED_HEAD bytes before its value. The
                    // last owner sees what every other one did before it let go.
                    std::string sh = shared_head(t->elem);
                    s += "    if (!p->ptr) return;\n    cx_usize* n = (cx_usize*)((char*)p->ptr - " + sh +
                         ");\n";
                    if (sched_ && drop_tells(t->elem)) s += "    " + sched_atomic("n", 16) + "\n";
                    s += "    if (__atomic_sub_fetch(n, 1, __ATOMIC_ACQ_REL)) return;\n";
                    if (!is_copy(t->elem)) s += "    " + drop_fn(t->elem) + "(&p->ptr[0]);\n";
                    s += "    cx_free(n, " + sh + " + sizeof(*p->ptr));\n";
                    break;
                }
                if (t->boxed) {
                    if (!is_copy(t->elem)) s += "    if (p->ptr) " + drop_fn(t->elem) + "(&p->ptr[0]);\n";
                    s += "    cx_free(p->ptr, sizeof(*p->ptr));\n";
                    break;
                }
                if (!is_copy(t->elem)) s += "    for (cx_usize i = 0; i < p->len; i++) " + drop_fn(t->elem) + "(&p->ptr[i]);\n";
                s += "    cx_free(p->ptr, p->cap * sizeof(*p->ptr));\n";
                break;
            case TypeKind::deque:
                if (!is_copy(t->elem)) {
                    s += "    for (cx_usize i = 0, j = p->head; i < p->len; i++, j = j + 1 == p->cap ? 0 : j + 1) " + drop_fn(t->elem) +
                         "(&p->ptr[j]);\n";
                }
                s += "    cx_free(p->ptr, p->cap * sizeof(*p->ptr));\n";
                break;
            case TypeKind::slot_map: s += "    " + ctype(t) + "_drop(p);\n"; break;
            case TypeKind::map:
            case TypeKind::set:
                if (t->table == TableKind::sorted) {
                    s += "    " + ctype(t) + "_clear(p);\n";
                    break;
                }
                if (t->table == TableKind::fastutil) {
                    s += "    if (!p->slots) return;\n";
                    if (!is_copy(slot_type(t))) s += each_slot(t, "p->", "    ", "        " + drop_fn(slot_type(t)) + "(&p->slots[i]);\n");
                    s += "    cx_free(p->slots, ((cx_usize)p->n + 1) * sizeof(*p->slots));\n";
                    if (!int_keys(t)) s += "    cx_free(p->hash, (cx_usize)p->n * sizeof(cx_u32));\n";
                    break;
                }
                if (t->table == TableKind::java) {
                    // A table never filled has no bins, but may keep its order (CLX-485); one moved
                    // out of is zeroed, so it has neither.
                    s += "    if (!p->heads) { cx_jt_forget_order(&p->t); return; }\n";
                    if (!is_copy(slot_type(t))) s += each_slot_unordered(t, "p->", "    ", "        " + drop_fn(slot_type(t)) + "(&p->nodes[i].v);\n");
                    s += "    cx_jt_free(&p->t, sizeof(" + jnode(t) + "));\n";
                    break;
                }
                // A table that was never filled, or was moved out of, has no slots.
                s += "    if (!p->mask) return;\n";
                if (!slot_plain(t)) s += each_full("p->", "    ", "        " + drop_slot(t, own_slot(t, "p->", "i")) + "\n");
                s += "    cx_table_free(p->ctrl, p->mask + 1, sizeof(" + slot_ctype(t) + "), " + table_extra(t, "p->mask + 1") + ");\n";
                break;
            case TypeKind::struct_:
                // A `@handle` struct's own `drop` first, which sees its fields as they are (CLX-332).
                // A value that might have moved away is zeroed where it moves, and dropped all the
                // same, so `drop` runs only on one with a field that isn't zero.
                if (t->item->drop_fn) {
                    s += "    if (" + any_set(t, "(*p)") + ") " + std::string(t->item->drop_fn->c_name) + "(p);\n";
                }
                for (const FieldDecl& f : t->item->fields) part_drop(f.resolved, "p->" + ident(f.name));
                if (is_panic_type(t)) s += "    cx_panic_trace_release(p->raw_trace);\n";
                break;
            case TypeKind::tuple:
                for (std::size_t i = 0; i < t->elems.size(); i++) part_drop(t->elems[i], "p->f" + std::to_string(i));
                break;
            case TypeKind::array:
                s += "    for (cx_usize i = 0; i < " + std::to_string(t->length) + "; i++) " + drop_fn(t->elem) + "(&p->v[i]);\n";
                break;
            case TypeKind::optional:
                if (is_niche_opt(t)) s += "    if (p->v.ptr) " + drop_fn(t->elem) + "(&p->v);\n";
                else s += "    if (p->has) " + drop_fn(t->elem) + "(&p->v);\n";
                break;
            // One that was moved out of has no table.
            case TypeKind::dyn: s += "    if (p->vt) p->vt->drop(p->data);\n"; break;
            case TypeKind::enum_: {
                s += "    switch (p->tag) {\n";
                const Slice<VariantDecl>& vs = t->item->variants;
                for (std::uint32_t i = 0; i < vs.size(); i++) {
                    bool any = false;
                    for (const Type* x : vs[i].types) any = any || !is_copy(x);
                    if (!any) continue;
                    s += "    case " + int_const(t->repr, vs[i].tag) + ":\n";
                    for (std::size_t k = 0; k < vs[i].types.size(); k++) {
                        if (is_copy(vs[i].types[k])) continue;
                        s += "        " + drop_fn(vs[i].types[k]) + "(&p->u.v" + std::to_string(i) + "." +
                             variant_field(t, i, k) + ");\n";
                    }
                    s += "        break;\n";
                }
                s += "    default: break;\n    }\n";
                break;
            }
            default: break;
        }
        return s;
    }

    // A copy of the value at `p` that owns memory of its own.
    std::string copy_body(const Type* t) {
        std::string c = ctype(t);
        if (t->kind == TypeKind::enum_ && t->has_data && approx_bytes(t) > 64) {
            std::string s = "    " + c + " r;\n    r.tag = p->tag;\n    switch (p->tag) {\n";
            const Slice<VariantDecl>& vs = t->item->variants;
            for (std::uint32_t i = 0; i < vs.size(); i++) {
                if (vs[i].types.empty()) continue;
                std::string v = std::to_string(i);
                s += "    case " + int_const(t->repr, vs[i].tag) + ":\n"
                     "        __builtin_memcpy(&r.u.v" + v + ", &p->u.v" + v + ", sizeof(r.u.v" + v + "));\n";
                for (std::size_t k = 0; k < vs[i].types.size(); k++) {
                    if (is_copy(vs[i].types[k])) continue;
                    std::string f = ".u.v" + v + "." + variant_field(t, i, k);
                    s += "        r" + f + " = " + copy_fn(vs[i].types[k]) + "(&p->" + f.substr(1) + ");\n";
                }
                s += "        break;\n";
            }
            s += "    default: break;\n    }\n    return r;\n";
            return s;
        }
        if (t->kind == TypeKind::optional && !is_niche_opt(t) && !is_copy(t->elem) && approx_bytes(t) > 64) {
            return "    " + c + " r;\n    r.has = p->has;\n    if (p->has) r.v = " + copy_fn(t->elem) +
                   "(&p->v);\n    return r;\n";
        }
        std::string s = "    " + c + " r = *p;\n";
        auto part_copy = [&](const Type* x, const std::string& to, const std::string& from) {
            if (!is_copy(x)) s += "    " + to + " = " + copy_fn(x) + "(&" + from + ");\n";
        };
        switch (t->kind) {
            case TypeKind::map:
            case TypeKind::set: {
                // The same shape, so the same leaves.
                if (t->table == TableKind::sorted) return "    return " + c + "_copy(p);\n";
                const Type* st = slot_type(t);
                if (t->table == TableKind::fastutil) {
                    // The same slots, so the same order.
                    std::string e = ctype(st), size = "((cx_usize)p->n + 1) * sizeof(" + e + ")";
                    s += "    if (!p->slots) return r;\n    r.slots = (" + e + "*)cx_alloc(" + size + ");\n";
                    if (!int_keys(t)) {
                        s += "    r.hash = (cx_u32*)cx_alloc((cx_usize)p->n * sizeof(cx_u32));\n"
                             "    __builtin_memcpy(r.hash, p->hash, (cx_usize)p->n * sizeof(cx_u32));\n";
                    }
                    if (is_copy(st)) {
                        s += "    __builtin_memcpy(r.slots, p->slots, " + size + ");\n";
                    } else {
                        s += "    __builtin_memset(r.slots, 0, " + size + ");\n";
                        s += each_slot(t, "p->", "    ", "        r.slots[i] = " + copy_fn(st) + "(&p->slots[i]);\n");
                    }
                    break;
                }
                if (t->table == TableKind::java) {
                    // The same bins, trees and order: the arrays as they are, then what they own.
                    // One never filled has no bins, but its order is its own too (CLX-485).
                    s += "    if (!p->heads) {\n"
                         "        if (p->order) {\n"
                         "            cx_usize bytes = (cx_usize)(p->order[1] + 2) * sizeof(cx_i32);\n"
                         "            r.order = (cx_i32*)cx_alloc(bytes);\n"
                         "            __builtin_memcpy(r.order, p->order, bytes);\n"
                         "        }\n"
                         "        return r;\n"
                         "    }\n"
                         "    r.t = cx_jt_copy(&p->t, sizeof(" + jnode(t) + "));\n";
                    if (!is_copy(st)) s += each_slot_unordered(t, "p->", "    ", "        r.nodes[i].v = " + copy_fn(st) + "(&p->nodes[i].v);\n");
                    break;
                }
                // The control bytes, and a linked table's list after them: the same slots, so the
                // same links (D109).
                std::string e = slot_ctype(t), extra = table_extra(t, "p->mask + 1");
                s += "    if (!p->mask) return r;\n    r.ctrl = cx_table_alloc(p->mask + 1, sizeof(" + e + "), " + extra +
                     ");\n    __builtin_memcpy(r.ctrl, p->ctrl, p->mask + 1 + CX_GROUP + " + extra + ");\n";
                if (slot_plain(t)) {
                    s += "    __builtin_memcpy(r.ctrl - (p->mask + 1) * sizeof(" + e + "), p->ctrl - (p->mask + 1) * sizeof(" + e + "), (p->mask + 1) * sizeof(" +
                         e + "));\n";
                } else {
                    s += each_full("p->", "    ", "        " + own_slot(t, "r.", "i") + " = " + copy_slot(t, own_slot(t, "p->", "i")) + ";\n");
                }
                break;
            }
            case TypeKind::list: {
                if (t->arena_list) break;
                if (t->shared) {
                    s += "    if (p->ptr) __atomic_add_fetch((cx_usize*)((char*)p->ptr - " + std::string(shared_head(t->elem)) +
                         "), 1, __ATOMIC_RELAXED);\n";
                    break;
                }
                if (t->boxed) {
                    std::string e = ctype(t->elem);
                    s = "    " + c + " r = {0};\n    if (!p->ptr) return r;\n    r.ptr = (" + e + "*)cx_alloc(sizeof(" + e + "));\n";
                    if (is_copy(t->elem)) s += "    r.ptr[0] = p->ptr[0];\n";
                    else s += "    r.ptr[0] = " + copy_fn(t->elem) + "(&p->ptr[0]);\n";
                    break;
                }
                std::string e = ctype(t->elem);
                s = "    " + c + " r = {0};\n    if (!p->len) return r;\n    r.ptr = (" + e + "*)cx_alloc(p->len * sizeof(" + e +
                    "));\n    r.len = r.cap = p->len;\n";
                if (is_copy(t->elem)) s += "    __builtin_memcpy(r.ptr, p->ptr, p->len * sizeof(" + e + "));\n";
                else s += "    for (cx_usize i = 0; i < p->len; i++) r.ptr[i] = " + copy_fn(t->elem) + "(&p->ptr[i]);\n";
                break;
            }
            case TypeKind::slot_map: return "    return " + c + "_copy(p);\n";
            case TypeKind::deque: {
                // In order from the first element, so the copy's ring starts at 0 (D110).
                std::string e = ctype(t->elem);
                s = "    " + c + " r = {0};\n    if (!p->len) return r;\n    r.ptr = (" + e + "*)cx_alloc(p->len * sizeof(" + e +
                    "));\n    r.len = r.cap = p->len;\n";
                if (is_copy(t->elem)) {
                    s += "    cx_usize a = p->cap - p->head < p->len ? p->cap - p->head : p->len;\n    __builtin_memcpy(r.ptr, p->ptr + p->head, a * sizeof(" +
                         e + "));\n    __builtin_memcpy(r.ptr + a, p->ptr, (p->len - a) * sizeof(" + e + "));\n";
                } else {
                    s += "    for (cx_usize i = 0, j = p->head; i < p->len; i++, j = j + 1 == p->cap ? 0 : j + 1) r.ptr[i] = " + copy_fn(t->elem) +
                         "(&p->ptr[j]);\n";
                }
                break;
            }
            case TypeKind::struct_:
                for (const FieldDecl& f : t->item->fields) part_copy(f.resolved, "r." + ident(f.name), "p->" + ident(f.name));
                if (is_panic_type(t)) s += "    r.raw_trace = cx_panic_trace_retain(p->raw_trace);\n";
                break;
            case TypeKind::tuple:
                for (std::size_t i = 0; i < t->elems.size(); i++) {
                    part_copy(t->elems[i], "r.f" + std::to_string(i), "p->f" + std::to_string(i));
                }
                break;
            case TypeKind::array:
                s += "    for (cx_usize i = 0; i < " + std::to_string(t->length) + "; i++) r.v[i] = " + copy_fn(t->elem) +
                     "(&p->v[i]);\n";
                break;
            case TypeKind::optional:
                if (is_niche_opt(t)) s += "    if (p->v.ptr) r.v = " + copy_fn(t->elem) + "(&p->v);\n";
                else s += "    if (p->has) r.v = " + copy_fn(t->elem) + "(&p->v);\n";
                break;
            case TypeKind::dyn: s += "    if (p->vt) r.data = p->vt->copy(p->data);\n"; break;
            case TypeKind::enum_: {
                s += "    switch (p->tag) {\n";
                const Slice<VariantDecl>& vs = t->item->variants;
                for (std::uint32_t i = 0; i < vs.size(); i++) {
                    bool any = false;
                    for (const Type* x : vs[i].types) any = any || !is_copy(x);
                    if (!any) continue;
                    s += "    case " + int_const(t->repr, vs[i].tag) + ":\n";
                    for (std::size_t k = 0; k < vs[i].types.size(); k++) {
                        if (is_copy(vs[i].types[k])) continue;
                        std::string f = ".u.v" + std::to_string(i) + "." + variant_field(t, i, k);
                        s += "        r" + f + " = " + copy_fn(vs[i].types[k]) + "(&p->" + f.substr(1) + ");\n";
                    }
                    s += "        break;\n";
                }
                s += "    default: break;\n    }\n";
                break;
            }
            default: break;
        }
        return s + "    return r;\n";
    }

    // The call that prints the value `v` of type `t`.
    std::string show_value(const Type* t, const std::string& v) {
        if (hand(t, prop_display)) return show_fn(t) + "(" + v + ");";
        if (is_int(t)) return t->is_signed ? "cx_print_i64((cx_i64)" + v + ");" : "cx_print_u64((cx_u64)" + v + ");";
        if (is_float(t)) return std::string(t->bits == 32 ? "cx_print_f32(" : "cx_print_f64(") + v + ");";
        if (is_simd(t)) {
            std::string sv = tmp(), i = tmp();
            return "{ " + ctype(t) + " " + sv + " = " + v +
                   "; cx_print_str(" + str_const("[") + "); for (cx_usize " + i + " = 0; " + i + " < " +
                   std::to_string(t->length) + "u; " + i + "++) { if (" + i + ") cx_print_str(" + str_const(", ") + "); " +
                   show_value(t->elem, sv + "[" + i + "]") + " } cx_print_str(" + str_const("]") + "); }";
        }
        switch (t->kind) {
            case TypeKind::bool_: return "cx_print_bool(" + v + ");";
            case TypeKind::char_: return "cx_print_char(" + v + ");";
            case TypeKind::rune: return "cx_print_rune(" + v + ");";
            case TypeKind::str: return "cx_print_str(" + v + ");";
            case TypeKind::string: return "cx_print_str(cx_sv(" + v + "));";
            case TypeKind::enum_:
                if (t->has_data) return show_fn(t) + "(" + v + ");";
                return "cx_print_str(" + enum_name_fn(t) + "(" + v + "));";
            case TypeKind::struct_: case TypeKind::tuple: case TypeKind::array: case TypeKind::list:
            case TypeKind::optional: case TypeKind::deque: case TypeKind::map: case TypeKind::set: case TypeKind::slot_map:
                return show_fn(t) + "(" + v + ");";
            case TypeKind::handle: return "cx_print_handle(" + v + ");";
            default: return "";
        }
    }

    ConstOut emit_const(Item* c) {
        ConstOut o;
        fn_ = nullptr;
        uses_ = &o.uses;
        if (!c->embed_file.empty()) {
            // An embedded file's bytes are defined once, in a file of their own (CLX-238).
            o.text = "extern const " + ctype(c->declared) + " " + std::string(c->c_name) + ";\n";
        } else {
            o.text = "static const " + ctype(c->declared) + " " + std::string(c->c_name) + " = " + const_init(c->value) + ";\n";
        }
        uses_ = nullptr;
        return o;
    }

    // The C file that defines a constant whose value is `embed("file")` (CLX-238): the file's
    // bytes, which the assembler reads with `.incbin`, as clang 18 has no `#embed`. Its size and
    // time are in the assembly, so its text, and the object and ThinLTO's code cached for it,
    // change when the file does. A type is written with `%`, as `@` starts a comment on 32-bit Arm.
    static CFile embed_group_c(const std::string& mod_prefix, const std::vector<const Item*>& cs) {
        std::string s = "// Generated by calx (embed). Do not edit.\n";
        for (const Item* c : cs) {
            std::string name(c->c_name), path(c->embed_file), size = std::to_string(c->embed_size);
            std::string stamp = "# " + path + ": " + size + " bytes, modified " + std::to_string(c->embed_time) + "\\n";
            s += "// The bytes of " + path + ", for `embed`.\n#ifdef _WIN32\n";
            s += "__asm__(\".section .rdata$" + name + ",\\\"dr\\\",discard," + name + "\\n.p2align 4\\n.globl " + name + "\\n" + stamp +
                 name + ":\\n.incbin \\\"" + path + "\\\"\\n.text\\n\");\n#elif defined(__APPLE__)\n";
            // Mach-O names C's symbols with a `_` before them, and has no `#` comments on Arm64, so the
            // size and time are local symbols there (CLX-279).
            s += "__asm__(\".section __TEXT,__const\\n.p2align 4\\n.globl _" + name + "\\n.private_extern _" + name + "\\n.set L" + name +
                 "_bytes, " + size + "\\n.set L" + name + "_time, " + std::to_string(c->embed_time) + "\\n_" + name +
                 ":\\n.incbin \\\"" + path + "\\\"\\n.text\\n\");\n#elif defined(__wasm__)\n";
            s += "__asm__(\".section .rodata." + name + ",\\\"\\\",@\\n.p2align 4\\n.globl " + name + "\\n.hidden " + name + "\\n" + stamp +
                 name + ":\\n.incbin \\\"" + path + "\\\"\\n.size " + name + ", " + size + "\\n\");\n#else\n";
            s += "__asm__(\".pushsection .rodata." + name + ",\\\"a\\\",%progbits\\n.p2align 4\\n.globl " + name + "\\n.hidden " + name +
                 "\\n.type " + name + ",%object\\n" + stamp + name + ":\\n.incbin \\\"" + path + "\\\"\\n.size " + name + ", " +
                 size + "\\n.popsection\\n\");\n#endif\n";
        }
        return {"embed_" + mod_prefix + ".c", s};
    }

    // A constant's value as a C initializer: an array is its elements in braces, as the struct
    // holding them, a tuple its elements in braces, rather than a compound literal, which C
    // allows only inside functions, and a struct its fields by name. Another constant is its
    // value, as C can't start a constant from one.
    std::string const_init(Expr* e) {
        if (e->has_bits) return expr(e);
        if ((e->kind == ExprKind::name || e->kind == ExprKind::self || e->kind == ExprKind::field) && e->ref == Ref::const_ &&
            e->item->value &&
            (e->type->kind == TypeKind::array || e->type->kind == TypeKind::tuple || e->type->kind == TypeKind::str ||
             e->type->kind == TypeKind::struct_)) {
            return const_init(e->item->value);
        }
        if (e->kind == ExprKind::string_lit) {
            std::string s = literal_text(e);
            return "{(const cx_u8*)" + c_string_literal(s) + ", " + std::to_string(s.size()) + "}";
        }
        if (e->type->kind == TypeKind::tuple) {
            std::string s = "{";
            for (std::size_t i = 0; i < e->parts->elems.size(); i++) s += (i ? ", .f" : " .f") + std::to_string(i) + " = " + const_init(e->parts->elems[i]);
            return s + " }";
        }
        if (e->type->kind == TypeKind::struct_) {
            // A struct literal, its fields left out at their defaults, or `Name()`, all at theirs
            // (CLX-247).
            const Item* st = e->type->item;
            std::string s = "{";
            for (std::size_t i = 0; i < st->fields.size(); i++) {
                Expr* v = e->kind == ExprKind::struct_lit && i < e->parts->elems.size() ? e->parts->elems[i] : nullptr;
                if (st->c_union) {
                    if (v) return "{ " + member(e->type, static_cast<std::uint32_t>(i)) + " = " + const_init(v) + " }";
                    continue;
                }
                if (!v) v = st->fields[i].default_value;
                s += (i ? ", " : " ") + member(e->type, static_cast<std::uint32_t>(i)) + " = " + const_init(v);
            }
            return s + " }";
        }
        if (e->type->kind != TypeKind::array) return expr(e);
        // A table of integers known when compiling, as std's Unicode tables are, is plain numbers,
        // which clang reads in half the time a cast for each takes, and one of bytes is a string,
        // which it reads in a tenth of it (CLX-235).
        const Type* el = e->type->elem;
        bool known = el && is_int(el) && !e->parts->repeat && !e->parts->elems.empty();
        for (std::size_t i = 0; known && i < e->parts->elems.size(); i++) known = e->parts->elems[i]->has_bits;
        if (known) {
            if (el->bits == 8) {
                std::string bytes;
                bytes.reserve(e->parts->elems.size());
                for (const Expr* x : e->parts->elems) bytes += static_cast<char>(x->const_bits & 0xFF);
                return "{ " + c_string_literal(bytes) + " }";
            }
            std::string s = "{{";
            for (std::size_t i = 0; i < e->parts->elems.size(); i++) s += (i ? ", " : " ") + plain_int(el, e->parts->elems[i]->const_bits);
            return s + " }}";
        }
        std::string s = "{{";
        if (e->parts->repeat) {
            std::string x = const_init(e->parts->elems[0]);
            for (std::uint64_t i = 0; i < e->type->length; i++) s += (i ? ", " : " ") + x;
        } else {
            for (std::size_t i = 0; i < e->parts->elems.size(); i++) s += (i ? ", " : " ") + const_init(e->parts->elems[i]);
        }
        return s + " }}";
    }

    // How a parameter of type `t` in mode `m` is passed: by pointer if it's a view (D48), else by
    // value. A function value's type passes them the same way, so it can point to the function.
    std::string param_ctype(const Type* t, ParamMode m) const {
        if (m == ParamMode::mut) return ctype(t) + "*";
        if (m == ParamMode::read && is_view_type(t)) return "const " + ctype(t) + "*";
        return ctype(t);
    }

    std::string extern_signature(const Item* f) const {
        std::string s = std::string(f->result_type->kind == TypeKind::never ? "__attribute__((noreturn)) " : "") +
                        ctype(f->result_type) + " " + std::string(f->c_name) + "(";
        bool env = f->is_closure && !f->plain;
        if (env) s += "const void* const*" + std::string(f->params.empty() ? "" : ", ");
        if (f->params.empty() && !env) s += "void";
        for (std::size_t i = 0; i < f->params.size(); i++) {
            const Local* l = f->params[i].local;
            if (i) s += ", ";
            if (l->is_view) s += (l->mode == ParamMode::mut ? "" : "const ") + ctype(l->type) + "* restrict";
            else s += ctype(l->type);
        }
        if (f->track_caller) {
            if (f->params.empty()) s.resize(s.size() - 4);  // no `void`
            s += std::string(f->params.empty() ? "" : ", ") + "const char*";
        }
        return s + ")";
    }

    static const Type* behind_pointers(const Type* t) {
        while (t->kind == TypeKind::pointer) t = t->elem;
        return t;
    }

    // The C type a pointer points at, noted as only named: the file declares it, and defines it only
    // if something else in it needs its layout (CLX-816).
    std::string pointee(const Type* t) {
        Uses* uses = uses_;
        uses_ = nullptr;
        std::string s = ctype(t);
        uses_ = uses;
        t = behind_pointers(t);
        if (uses_ && is_named_type(t)) uses_->add_fwd_type(t);
        return s;
    }

    // What a parameter is called in C. A function can have any number of `_`, where C takes one.
    std::string param_name(const Item* f, std::size_t i) const {
        const Local* l = f->params[i].local;
        for (std::size_t j = 0; j < i; j++) {
            if (l->name && f->params[j].local->name == l->name) return "cx_p" + std::to_string(i);
        }
        return local_name(l);
    }

    std::string signature(const Item* f) {
        // `-> never` (CLX-153): clang then knows that code after a call isn't reached.
        std::string s = std::string(f->result_type->kind == TypeKind::never ? "__attribute__((noreturn)) " : "") +
                        ctype(f->result_type) + " " + std::string(f->c_name) + "(";
        // A closure's function reads what it captures through their addresses (CLX-98).
        bool env = f->is_closure && !f->plain;
        if (env) s += "const void* const* cx_env" + std::string(f->params.empty() ? "" : ", ");
        if (f->params.empty() && !env) s += "void";
        for (std::size_t i = 0; i < f->params.size(); i++) {
            const Local* l = f->params[i].local;
            if (i) s += ", ";
            if (l->is_view) {
                // D48: views never overlap, so they can be `restrict`. A copied view's pointer has
                // a name of its own, and its name is the copy's.
                s += (l->mode == ParamMode::mut ? "" : "const ") + pointee(l->type) + "* restrict " +
                     (copied(f, l).empty() ? "" : "cx_in_") + param_name(f, i);
            } else {
                s += ctype(l->type) + " " + param_name(f, i);
            }
        }
        if (f->track_caller) {
            if (f->params.empty()) s.resize(s.size() - 4);  // no `void`
            s += std::string(f->params.empty() ? "" : ", ") + "const char* cx_caller";
        }
        return s + ")";
    }

    // --- output ------------------------------------------------------------------------------

    void emit_line_directive_if_needed() {
        if (!opt_.line_directives || want_file_ == kNoFile) return;
        if (emitted_file_ == want_file_ && emitted_line_ == want_line_) return;
        if (emitted_file_ != want_file_) {
            out_ += "#line " + std::to_string(want_line_) + " " + line_path(abs_path(want_file_)) + "\n";
        } else {
            out_ += "#line " + std::to_string(want_line_) + "\n";
        }
        emitted_file_ = want_file_;
        emitted_line_ = want_line_;
    }

    void line(const std::string& s) {
        emit_line_directive_if_needed();
        out_.append(static_cast<std::size_t>(indent_) * 4, ' ');
        out_ += s;
        out_ += '\n';
        if (emitted_line_ != 0) {
            if (s.find('\n') == std::string::npos) emitted_line_++;
            else emitted_line_ = 0;  // multi-line captured snippet may have moved C's line counter
        }
    }

    // `#line`. Records the desired Calx source line; emitted lazily before the next C line only
    // when C's natural line counter wouldn't already land on it.
    void directive(Span s) {
        if (!opt_.line_directives) return;
        auto [ln, col] = sources_.file(s.file).position(s.begin);
        (void)col;
        if (want_file_ != kNoFile && s.file != want_file_) line_files_mixed_ = true;
        want_file_ = s.file;
        want_line_ = ln;
    }

    const std::string& abs_path(std::uint32_t file) {
        auto it = abs_paths_.find(file);
        if (it != abs_paths_.end()) return it->second;
        std::error_code ec;
        std::filesystem::path p = std::filesystem::absolute(sources_.file(file).path, ec);
        std::string s = (ec ? std::filesystem::path(sources_.file(file).path) : p).generic_string();
        return abs_paths_.emplace(file, s).first->second;
    }

    // `path:line:col`, for panic messages.
    std::string location(Span s) {
        // In a function marked `@track_caller`, every panic names the place that called it. A
        // `parallel for` body is a C function of its own, so its panics name their own places.
        if (fn_ && fn_->track_caller && !in_par_body_) return "cx_caller";
        auto [ln, col] = sources_.file(s.file).position(s.begin);
        return c_string_literal(sources_.file(s.file).path + ":" + std::to_string(ln) + ":" + std::to_string(col));
    }

    // What a call to a `@track_caller` function passes it: this call's place, a zero byte, and the
    // name of the function the call is in, which `caller()` reads (CLX-175). Or the place this
    // function's own caller gave it, passed on.
    std::string caller_arg(Span s) {
        if (fn_ && fn_->track_caller && !in_par_body_) return "cx_caller";
        std::string where = location(s);
        std::string_view name = !fn_ ? std::string_view("<module>") : fn_->is_closure || !fn_->name ? std::string_view("<closure>") : text(fn_->name);
        return where + " \"\\000\" " + c_string_literal(name);
    }

    // The parts one after another. What's between braces is worked out in the order it's written, which
    // the operands of `+` aren't, so the names of the temporaries, and the order they're dropped in, are
    // the same whatever compiler built this one.
    static std::string pieces(std::initializer_list<std::string> parts) {
        std::string s;
        for (const std::string& p : parts) s += p;
        return s;
    }

    std::string tmp() { return "cx_t" + std::to_string(++tmp_); }

    // Runs `body` with the output redirected, and returns what it wrote.
    std::string capture(const std::function<void()>& body) {
        std::string saved;
        saved.swap(out_);
        emitted_line_ = 0;
        body();
        emitted_line_ = 0;
        saved.swap(out_);
        return saved;
    }

    // --- functions and statements --------------------------------------------------------------

    FnOut emit_fn(Item* f) {
        FnOut o;
        fn_ = f;
        tmp_ = 0;
        frames_.clear();
        loop_frames_.clear();
        hidden_names_.clear();
        aliases_.clear();
        local_max_.clear();
        len_of_.clear();
        loop_bounded_by_.clear();
        unchecked_indices_.clear();
        hoisted_list_ptrs_.clear();
        cont_suffix_loop_ = 0;
        cont_suffix_.clear();
        placed_.clear();
        on_stack_.clear();
        stack_left_ = kStackListsBytes;
        makes_pointers_.reset();
        for (std::size_t i = 1; i < f->params.size(); i++) {
            std::string n = param_name(f, i);
            if (n != local_name(f->params[i].local)) aliases_.emplace(f->params[i].local, std::move(n));
        }
        helpers_.clear();
        out_.clear();
        emitted_file_ = kNoFile;
        emitted_line_ = 0;
        want_file_ = kNoFile;
        want_line_ = 0;
        line_files_mixed_ = false;
        directive(f->name_span);
        emit_line_directive_if_needed();
        // Copied out rather than swapped, so `out_` keeps the room the biggest function so far
        // needed, and each function's text is one allocation of its size (CLX-240).
        o.directive = out_;
        out_.clear();
        if (emitted_line_ != 0) emitted_line_++;  // signature + ` {\n` is one C line
        uses_ = &o.sig_uses;
        o.sig = signature(f);
        uses_ = &o.uses;
        out_ += " {\n";
        const std::size_t top = out_.size() - 1;
        starts_again_ = false;
        indent_ = 1;
        copies_.clear();
        copying_ = false;
        loop_depth_ = 0;
        // Lines of `CX_VIEW` hints, which say that a view or a capture points at a whole value, and
        // the names and types each is for.
        struct Hint {
            std::size_t at;  // where the line ends in `out_`, empty until `finish`
            std::vector<std::pair<std::string, const Type*>> views;
        };
        std::vector<Hint> hints;
        auto hint = [&](std::vector<std::pair<std::string, const Type*>>& views) {
            if (views.empty()) return;
            line("");
            hints.push_back({out_.size() - 1, std::move(views)});
            views.clear();
        };
        auto finish = [&] {
            // The hint needs the type's layout, and a file that only passes a view on shouldn't
            // change with it (CLX-816). Now that what the function uses is known, only that gets
            // one. A function a view is passed to says the same of what it reads.
            for (std::size_t i = hints.size(); i-- > 0;) {
                std::string s;
                for (const auto& [v, t] : hints[i].views) {
                    if (is_named_type(t) && !uses_->has(t) && !o.sig_uses.has(t)) continue;
                    s += (s.empty() ? "CX_VIEW(" : " CX_VIEW(") + v + ");";
                }
                if (s.empty()) out_.erase(hints[i].at - 4, 4);  // the line's indent
                else out_.insert(hints[i].at, s);
            }
            if (starts_again_) out_.insert(top, " cx_top:;");
            indent_ = 0;
            out_ += "}\n\n";
            o.body = out_;
            out_.clear();
            o.helpers.swap(helpers_);
            uses_ = nullptr;
        };
        if (f->isolate) {
            // It uses what its views point at, sizes included.
            for (const Param& p : f->params) (void)ctype(p.local->type);
            if (f->isolate >= 9) global_body(f);
            else isolate_body(f);
            finish();
            return o;
        }
        // A tick as the function starts, so recursion runs out of fuel too (CLX-6), and a check of
        // the stack inside a plugin's call (CLX-74).
        if (opt_.fuel) line(opt_.plugin_interrupt ? "CX_PLUGIN_ENTER();" : "CX_FUEL_ENTER();");
        else if (opt_.plugin_stack) line("CX_STACK_ENTER();");
        std::vector<std::pair<std::string, const Type*>> views;
        for (const Param& p : f->params) {
            if (!p.local->is_view) continue;
            std::vector<std::string> paths = copied(f, p.local);
            if (paths.empty()) {
                views.emplace_back(local_name(p.local), p.local->type);
                continue;
            }
            hint(views);
            // The view's name points at the caller's value, and at the copy while a loop runs
            // (CLX-162).
            std::string v = local_name(p.local), t = ctype(p.local->type);
            line("CX_VIEW(cx_in_" + v + "); " + t + " cx_cp_" + v + "; " + t + "* " + v + " = cx_in_" + v + ";");
            copies_.push_back({p.local, v, std::move(paths)});
        }
        hint(views);
        // A closure's captures, as pointers to the code around it's locals (CLX-98). Those it
        // changes, passed to an `FnMut` bound, are pointers to values it can write (CLX-161): no
        // other argument of the call can reach them (D48), so they're `restrict` too.
        std::vector<const Local*> pointed;
        for (std::size_t k = 0; k < f->captures.size(); k++) {
            const Local* l = f->captures[k];
            std::string v = local_name(l);
            std::string t = pointee(l->type);
            std::string c = std::find(f->changes.begin(), f->changes.end(), l) != f->changes.end() ? "" : "const ";
            line(c + t + "* restrict " + v + " = (" + c + t + "*)cx_env[" + std::to_string(k) + "];");
            views.emplace_back(v, l->type);
            if (!l->is_view && par_pointers_.insert(l).second) pointed.push_back(l);
        }
        hint(views);
        if (is_black_box(f)) {
            // An empty instruction that clang must assume reads and writes the argument, and any
            // memory, so it can't know what `black_box` gives back, nor move work across it.
            for (const Param& p : f->params) line("__asm__ volatile(\"\" : : \"r\"(&" + local_name(p.local) + ") : \"memory\");");
        }
        if (int h = hint_builtin(f)) {
            if (h == 1 || h == 2) {
                line("return __builtin_expect(" + local_name(f->params[0].local) + ", " + (h == 1 ? "1" : "0") + ");");
                finish();
                return o;
            }
            if (h == 3 || h == 4 || h == 5) {
                const char* ord = h == 3 ? "__ATOMIC_ACQUIRE" : h == 4 ? "__ATOMIC_RELEASE" : "__ATOMIC_SEQ_CST";
                line(std::string("__atomic_thread_fence(") + ord + ");");
                finish();
                return o;
            }
            if (h == 7) {
                line("CX_SPIN_PAUSE();");
                finish();
                return o;
            }
            if (h == 6) {
                if (f->result_type->kind != TypeKind::unit) {
                    line(ctype(f->result_type) + " cx_u; return cx_u;");
                }
                finish();
                return o;
            }
        }
        stmts(f->body, /*value=*/false);
        for (const Local* l : pointed) par_pointers_.erase(l);
        write_back();
        if (f->result_type->is_result && f->result_type->item->variants[0].types.empty()) {
            line("return " + variant_value(f->result_type, 0, {}) + ";");
        }
        if (f->result_type->kind == TypeKind::never) line("__builtin_unreachable();");
        finish();
        return o;
    }

    // With `--fuel`, a tick: one turn of a loop, written where `continue` goes, or a function
    // entered. `CX_FUEL_TICK` takes one from the thread's fuel and panics when it's gone, which
    // std.plugin's calls catch (CLX-6). Without it, nothing is written, so the code is as fast as
    // before. With `--plugin-interrupt`, a tick now and then looks at the host's flag too.
    void fuel_tick() {
        if (opt_.fuel) line(opt_.plugin_interrupt ? "CX_PLUGIN_TICK();" : "CX_FUEL_TICK();");
    }

    // The ticks of a loop of `n` turns, at once as it starts.
    std::string fuel_charge(const std::string& n) const {
        return (opt_.plugin_interrupt ? "CX_PLUGIN_CHARGE(" : "CX_FUEL_CHARGE(") + n + ");";
    }

    // An instance of std.panic's `isolate`, `isolate_owned` or `isolate_unsafe` (CLX-535): what it
    // was given goes into a struct on the stack, a function of its own calls the closure or the
    // function there and keeps what it gives back, and the runtime runs that under a catch. A panic
    // comes back to `cx_isolate`, which gives 0, and leaves what the call made, and the input it
    // owned, where they are: nothing here drops them. The error is std.panic's `caught()`.
    //
    // std.plugin's `enter` (4), `enter_mut` (5) and `enter_copy` (6) are written the same way, but
    // call `cx_plugin_call`, which runs the function in the plugin's heap, with its fuel, and
    // resets the heap when it panics (CLX-74). Their error is std.plugin's `stop_of(caught())`, a
    // `Stop`. `enter` gives back what the function gave, in the heap, for the `Instance` that keeps
    // it. `enter_copy` gives a copy, made outside the heap, drops what the function gave, and resets
    // the heap, and `enter_mut` gives the function the instance's state, the value in its box, as a
    // `mut` view, gives back a copy of what it gave too, and when the call panics, empties the box
    // without dropping it, as its memory went with the heap, and marks the instance stopped.
    // `enter_read` (7) does the same, but gives the function the state as it takes a read
    // parameter, its address for a view type (CLX-625). Here, where the result can be `()`, rather
    // than in std.plugin, which couldn't name nothing.
    // std.memory's `Global<T>.put` and `Global<T>.take` (CLX-738): the value's bytes move into or
    // out of the cell the runtime keeps for `T`, which each function finds the first time it's
    // called. The cell is named after `Global<T>`'s C name, the same in every file of the program,
    // and found among this binary's, so a library's are its own.
    void global_body(Item* f) {
        bool put = f->isolate == 9;
        const Type* t = put ? f->params[0].local->type : f->result_type->elem;
        const Type* g = f->impl_type;
        std::string key = g && (g->kind == TypeKind::struct_) ? std::string(g->item->c_name) : part(t);
        std::string drop = is_copy(t) ? std::string("0") : "(void (*)(void*))" + drop_fn(t);
        std::string at = location(f->name_span);
        line("static cx_global* cx_g;");
        line("cx_global* cx_c = __atomic_load_n(&cx_g, __ATOMIC_ACQUIRE);");
        line("if (__builtin_expect(!cx_c, 0)) {");
        line("    cx_c = cx_global_cell((const void*)(cx_usize)&cx_global_cell, " + c_string_literal(key) + ", sizeof(" +
             ctype(t) + "), " + drop + ");");
        line("    __atomic_store_n(&cx_g, cx_c, __ATOMIC_RELEASE);");
        line("}");
        if (put) {
            const Local* v = f->params[0].local;
            std::string value = v->is_view ? local_name(v) : "&" + local_name(v);
            line(ctype(t) + " cx_old;");
            if (is_copy(t)) {
                line("(void)cx_global_put(cx_c, " + value + ", &cx_old, " + at + ");");
            } else {
                line("if (cx_global_put(cx_c, " + value + ", &cx_old, " + at + ")) " + drop_fn(t) + "(&cx_old);");
            }
            return;
        }
        line(ctype(f->result_type) + " cx_r = " + zeros(f->result_type) + ";");
        line((is_niche_opt(f->result_type) ? "(void)" : "cx_r.has = ") + std::string("cx_global_take(cx_c, &cx_r.v, ") + at + ");");
        line("return cx_r;");
    }

    void isolate_body(Item* f) {
        int kind = f->isolate;
        bool owned = kind == 2, plugin = kind >= 4, state = kind == 5 || kind == 7;
        const Local* fl = f->params[owned ? 1 : state ? 5 : plugin ? 2 : 0].local;
        const Local* in = owned ? f->params[0].local : nullptr;
        const Local* sl = state ? f->params[2].local : nullptr;   // `mut Box<S>`
        const Local* stl = state ? f->params[3].local : nullptr;  // `mut bool`
        const Local* rl = state ? f->params[4].local : nullptr;   // what the call reads
        Type* rt = f->result_type;
        const VariantDecl& okv = rt->item->variants[0];
        const Type* ot = okv.types.empty() ? nullptr : okv.types[0];
        std::string name = "cx_iso_" + std::string(f->c_name), st = "struct " + name;
        auto as_param = [&](const Local* l) {
            return l->is_view ? (l->mode == ParamMode::mut ? "" : "const ") + ctype(l->type) + "*" : ctype(l->type);
        };
        bool copy_out = plugin && ot && kind != 4 && !is_copy(ot);
        std::string fields = " " + ctype(fl->type) + " f;";
        if (in) fields += " " + ctype(in->type) + " in;";
        if (sl) fields += " " + as_param(sl) + " s; " + as_param(rl) + " r;";
        if (ot) fields += " " + ctype(ot) + " out;";
        if (copy_out) fields += " " + ctype(ot) + " res;";
        std::vector<std::string> args;
        if (in) args.push_back("cx_k->in");
        if (sl) {
            args.push_back(kind == 7 ? given(fl->type->elems[0], "cx_k->s->ptr[0]") : "&cx_k->s->ptr[0]");
            args.push_back("cx_k->r");
        }
        std::string call = call_given(fl->type, "cx_k->f", args);
        helpers_ += st + " {" + fields + " };\n";
        helpers_ += "static void " + name + "_run(void* cx_p) {\n    " + st + "* cx_k = (" + st + "*)cx_p;\n    " +
                    (ot ? "cx_k->out = " : "") + call + ";\n}\n\n";
        if (copy_out) {
            helpers_ += "static void " + name + "_copy(void* cx_p) {\n    " + st + "* cx_k = (" + st +
                        "*)cx_p;\n    cx_k->res = " + copy_fn(ot) + "(&cx_k->out);\n    " + drop_fn(ot) +
                        "(&cx_k->out);\n}\n\n";
        }
        line(st + " cx_k;");
        line("cx_k.f = " + local_name(fl) + ";");
        if (in) line("cx_k.in = " + local_name(in) + ";");
        if (sl) {
            line("cx_k.s = " + local_name(sl) + ";");
            line("cx_k.r = " + local_name(rl) + ";");
        }
        Item* caught = prog_.panic_caught;
        if (uses_) uses_->add_fn(caught);
        if (!plugin) {
            std::vector<std::string> ok_values;
            if (ot) ok_values.push_back("cx_k.out");
            line("if (cx_isolate(" + name + "_run, &cx_k)) return " + variant_value(rt, 0, ok_values) + ";");
            if (opt_.fuel) {
                line("cx_fuel_disarm();");
                line(ctype(caught->result_type) + " cx_caught = " + std::string(caught->c_name) + "();");
                line("cx_fuel_restore();");
                line("return " + variant_value(rt, 1, {"cx_caught"}) + ";");
            } else {
                line("return " + variant_value(rt, 1, {std::string(caught->c_name) + "()"}) + ";");
            }
            return;
        }
        std::string heap = local_name(f->params[0].local);
        std::string fuel = local_name(f->params[1].local);
        if (kind == 8) {
            line("if (cx_plugin_call_slots(" + heap + ", " + fuel + ", " + name + "_run, " +
                 (copy_out ? name + "_copy" : std::string("0")) + ", &cx_k, " + local_name(f->params[3].local) +
                 ", " + local_name(f->params[4].local) + ")) {");
        } else if (copy_out || kind == 6) {
            line("if (cx_plugin_call_out(" + heap + ", " + fuel + ", " + name + "_run, " +
                 (copy_out ? name + "_copy" : std::string("0")) + ", &cx_k, " + (kind == 6 ? "1" : "0") + ")) {");
        } else {
            line("if (cx_plugin_call(" + heap + ", " + fuel + ", " + name + "_run, &cx_k)) {");
        }
        indent_++;
        std::vector<std::string> ok_values;
        if (copy_out) ok_values.push_back("cx_k.res");
        else if (ot) ok_values.push_back("cx_k.out");
        line("return " + variant_value(rt, 0, ok_values) + ";");
        indent_--;
        line("}");
        if (sl) {
            line("__builtin_memset(" + local_name(sl) + ", 0, sizeof *" + local_name(sl) + ");");
            line("*" + local_name(stl) + " = 1;");
        }
        Item* stopped = prog_.plugin_stopped;
        if (uses_) uses_->add_fn(stopped);
        if (opt_.fuel) {
            line("cx_fuel_disarm();");
            line(ctype(stopped->result_type) + " cx_stop = " + std::string(stopped->c_name) + "(" +
                 std::string(caught->c_name) + "());");
            line("cx_fuel_restore();");
            line("return " + variant_value(rt, 1, {"cx_stop"}) + ";");
        } else {
            line("return " + variant_value(rt, 1, {std::string(stopped->c_name) + "(" + std::string(caught->c_name) + "())"}) + ";");
        }
    }

    // What `f` copies of its `mut` view `l` into a local, which its loops work on, each written
    // back as it ends (`around_loop`): the paths of the scalars it copies, or none. A function
    // with a loop copies a view of a list, a deque or a `String`, or the fields it names of a
    // struct, up to 8 scalars, when they hold one, so clang keeps the list's pointer, length and
    // capacity in registers: through the view, it reads them back after every store of a byte or
    // an `i64`, since either could be one of them, even though the view is `restrict` (D159).
    // Nothing else sees the value until the loop ends, since `mut` views never overlap (D48) and
    // a panic ends the program.
    //
    // A function without a loop reads a field back at most once for each store, which costs
    // about what writing the copy back does, so it isn't copied. The copy is made a scalar at a
    // time, since clang keeps a part of a struct that's only ever copied whole, such as an
    // optional the function doesn't look at, in memory, and copies it again at each call to a
    // method it puts inline, which made a writer's loop twice as slow. And fields the function
    // doesn't name aren't copied, since writing back one it didn't change still costs a store.
    // Worked out once for each view: a function's signature is written in each file that calls it,
    // and each time this walks the function's body (CLX-240).
    const std::vector<std::string>& copied(const Item* f, const Local* l) const {
        auto found = copied_memo_.find(l);
        if (found != copied_memo_.end()) return found->second;
        return copied_memo_.emplace(l, copied_paths(f, l)).first->second;
    }

    std::vector<std::string> copied_paths(const Item* f, const Local* l) const {
        std::vector<std::string> paths;
        if (!l->is_view || l->mode != ParamMode::mut || is_black_box(f) || !f->body) return paths;
        const Type* t = l->type;
        if (t->kind != TypeKind::list && t->kind != TypeKind::deque && t->kind != TypeKind::string &&
            t->kind != TypeKind::struct_)
            return paths;
        ViewUse u;
        if (t->kind == TypeKind::struct_) u.fields.assign(t->item->fields.size(), false);
        view_use(f->body, l, u);
        if (!u.loop) return paths;
        bool list = false, ok = true;
        if (t->kind != TypeKind::struct_ || u.whole) {
            ok = scalars(t, "", paths, list);
        } else {
            for (std::size_t i = 0; i < u.fields.size() && ok; i++) {
                const FieldDecl& fd = t->item->fields[i];
                if (u.fields[i]) ok = fd.resolved && scalars(fd.resolved, "." + ident(fd.name), paths, list);
            }
        }
        if (!ok || !list || paths.size() > 8) paths.clear();
        return paths;
    }

    // How a function's body uses one of its views: whether it names the view on its own, as when
    // it gives the view to a call, or which of its fields it names, as `self.data`; and whether
    // the body has a loop.
    struct ViewUse {
        bool whole = false;
        bool loop = false;
        std::vector<bool> fields;
    };

    void view_use(Expr* e, const Local* l, ViewUse& u) const {
        auto is_l = [&](const Expr* x) { return (x->kind == ExprKind::name || x->kind == ExprKind::self) && x->local == l; };
        switch (e->kind) {
            case ExprKind::name: case ExprKind::self:
                if (e->local == l) u.whole = true;
                return;
            case ExprKind::field:
                if (e->lhs && is_l(e->lhs)) {
                    if (!e->is_tuple_index && e->field_index < u.fields.size()) {
                        u.fields[e->field_index] = true;
                    } else {
                        u.whole = true;
                    }
                    return;
                }
                break;
            case ExprKind::call:
                // A method's receiver, as `self` in `self.grow()`, is used whole, not as a field.
                if (e->callee && e->callee->kind == ExprKind::field) {
                    if (e->callee->lhs) view_use(e->callee->lhs, l, u);
                    for (Arg& a : e->args) view_use(a.value, l, u);
                    if (e->parts->trailing) view_use(e->parts->trailing, l, u);
                    return;
                }
                break;
            case ExprKind::loop: u.loop = true; break;
            default: break;
        }
        each_child(e, [&](Expr* x) { view_use(x, l, u); }, [&](Block* b) { view_use(b, l, u); });
    }

    void view_use(Block* b, const Local* l, ViewUse& u) const {
        for (Stmt* s : b->stmts) {
            if (s->kind == StmtKind::while_ || s->kind == StmtKind::for_) u.loop = true;
        }
        each_child(b, [&](Expr* x) { view_use(x, l, u); }, [&](Block* c) { view_use(c, l, u); });
    }

    // Adds the paths from a value of `t` to the scalars it's made of in C, such as `.data.len`,
    // and says whether it could: a map, for one, isn't broken down. `list` is set when the value
    // holds a list, a deque or a `String`, whose buffer a store might be to as far as clang knows.
    bool scalars(const Type* t, const std::string& at, std::vector<std::string>& paths, bool& list) const {
        auto add = [&](std::initializer_list<const char*> fields) {
            for (const char* f : fields) paths.push_back(at + "." + f);
            return true;
        };
        switch (t->kind) {
            case TypeKind::bool_: case TypeKind::int_: case TypeKind::char_: case TypeKind::rune:
            case TypeKind::float_: case TypeKind::simd: case TypeKind::pointer: case TypeKind::fn_:
                paths.push_back(at);
                return true;
            case TypeKind::enum_:
                if (t->has_data) return false;
                paths.push_back(at);
                return true;
            case TypeKind::str: return add({"ptr", "len"});
            case TypeKind::string:
                list = true;
                return add({"ptr", "len", "cap"});
            case TypeKind::list:
                if (is_single_ptr_box(t)) {
                    return add({"ptr"});
                }
                list = true;
                return t->arena_list ? add({"ptr", "len", "cap", "arena"}) : add({"ptr", "len", "cap"});
            case TypeKind::deque:
                list = true;
                return add({"ptr", "len", "cap", "head"});
            case TypeKind::optional:
                return is_niche_opt(t) ? scalars(t->elem, at + ".v", paths, list)
                                       : scalars(t->elem, at + ".v", paths, list) && add({"has"});
            case TypeKind::struct_:
                if (t->item->c_union) return false;
                for (const FieldDecl& fd : t->item->fields) {
                    if (!fd.resolved || !scalars(fd.resolved, at + "." + ident(fd.name), paths, list)) return false;
                }
                return true;
            case TypeKind::tuple:
                for (std::size_t i = 0; i < t->elems.size(); i++) {
                    if (!scalars(t->elems[i], at + ".f" + std::to_string(i), paths, list)) return false;
                }
                return true;
            default: return false;
        }
    }

    // Writes each copied view back, as the function returns from inside a loop that works on the
    // copies.
    void write_back() {
        if (in_par_body_ || !copying_) return;
        for (const Copy& c : copies_) {
            if (!c.live) continue;
            std::string s;
            for (const std::string& p : c.paths) s += (s.empty() ? "" : " ") + ("cx_in_" + c.name + "->" + p.substr(1)) + " = cx_cp_" + c.name + p + ";";
            line(s);
        }
    }

    // CLX-162: a function copies its views just before the loops that aren't inside another,
    // the first of a block's to its last, and writes them back just after, rather than as it
    // starts and returns. So a small helper
    // whose loop is in a branch it seldom takes, called once for each rune or row, doesn't pay
    // for the copies on the paths that skip the loop, and a loop gets the copies it needs. Between
    // loops the view's name points at the caller's value, which a few reads and stores outside a
    // loop cost no more through. Only the views the loops name, as `names` says, are copied for
    // them. A loop inside an expression, which a statement can't be put around, works on the
    // caller's value, as the loops inside it do.
    template <typename N, typename F>
    void around_loop(N&& names, F&& emit) {
        if (copies_.empty() || copying_ || loop_depth_ > 0 || in_par_body_) {
            emit();
            return;
        }
        for (Copy& c : copies_) {
            c.live = names(c.local);
            if (!c.live) continue;
            std::string text;
            for (const std::string& p : c.paths) text += ("cx_cp_" + c.name + p) + " = cx_in_" + c.name + "->" + p.substr(1) + "; ";
            line(text + c.name + " = &cx_cp_" + c.name + ";");
        }
        copying_ = true;
        emit();
        copying_ = false;
        for (Copy& c : copies_) {
            if (!c.live) continue;
            std::string text;
            for (const std::string& p : c.paths) text += ("cx_in_" + c.name + "->" + p.substr(1)) + " = cx_cp_" + c.name + p + "; ";
            line(text + c.name + " = cx_in_" + c.name + ";");
            c.live = false;
        }
    }

    // Whether a statement or an expression names the view `l` anywhere in it.
    bool expr_names(Expr* e, const Local* l) const {
        ViewUse u;
        view_use(e, l, u);
        return u.whole || std::find(u.fields.begin(), u.fields.end(), true) != u.fields.end();
    }

    bool stmt_names(Stmt* s, const Local* l) const {
        for (Expr* x : {s->value, s->cond, s->target, s->else_, s->pool, s->range_of, s->text_sep, s->zip_with, s->step, s->iter_next}) {
            if (x && expr_names(x, l)) return true;
        }
        for (Block* b : {s->body, s->else_block}) {
            if (!b) continue;
            ViewUse u;
            view_use(b, l, u);
            if (u.whole || std::find(u.fields.begin(), u.fields.end(), true) != u.fields.end()) return true;
        }
        return false;
    }

    // Whether an expression gives the view `l` on, whole, to the function being emitted.
    bool given_to_self(Expr* e, const Local* l) const {
        auto is_l = [&](const Expr* x) { return x && (x->kind == ExprKind::name || x->kind == ExprKind::self) && x->local == l; };
        if (e->kind == ExprKind::call && e->item == fn_ && std::any_of(e->ordered_args.begin(), e->ordered_args.end(), is_l)) return true;
        bool found = false;
        each_child(e, [&](Expr* x) { found = found || given_to_self(x, l); },
                   [&](Block* b) { found = found || given_to_self(b, l); });
        return found;
    }

    bool given_to_self(Block* b, const Local* l) const {
        bool found = false;
        each_child(b, [&](Expr* x) { found = found || given_to_self(x, l); },
                   [&](Block* c) { found = found || given_to_self(c, l); });
        return found;
    }

    bool given_to_self(Stmt* s, const Local* l) const {
        for (Expr* x : {s->value, s->cond, s->range_of, s->step}) {
            if (x && given_to_self(x, l)) return true;
        }
        return (s->body && given_to_self(s->body, l)) || (s->else_block && given_to_self(s->else_block, l));
    }

    // Whether a statement is a loop, or a loop given to a name, so a copy can go around it.
    static bool loop_stmt(const Stmt* s) {
        if (s->kind == StmtKind::while_ || s->kind == StmtKind::for_) return true;
        bool takes = s->kind == StmtKind::expr || s->kind == StmtKind::let || s->kind == StmtKind::assign;
        return takes && s->value && s->value->kind == ExprKind::loop;
    }

    // Counts the loops being emitted, for the time `f` runs, so a copy goes only around the
    // outermost.
    template <typename F>
    void in_loop(Span span, F&& f) {
        Span outer = loop_span_;
        loop_span_ = span;
        loop_depth_++;
        f();
        loop_depth_--;
        loop_span_ = outer;
    }

    // `std.hint.black_box`, or an instance of it. Its Calx body says what it gives back; the
    // emitter adds what hides that from clang.
    bool is_black_box(const Item* f) const {
        const Item* g = f->origin ? f->origin : f;
        if (!g->module || text(g->name) != "black_box") return false;
        const Path& m = g->module->name;
        return m.parts.size() == 2 && text(m.parts[0]) == "std" && text(m.parts[1]) == "hint";
    }

    // In a program that uses std.schedule, the clocks, `sleep` and random bytes are the check's on a
    // thread it runs, so the same schedule gives the same run (runtime/calx_sched.c).
    std::string_view sched_name(std::string_view fname) const {
        if (!sched_) return fname;
        if (fname == "cx_clock_ns") return "cx_sched_clock_ns";
        if (fname == "cx_clock_unix_ms") return "cx_sched_clock_unix_ms";
        if (fname == "cx_crypto_random") return "cx_sched_crypto_random";
        if (fname == "cx_thread_sleep") return "cx_sched_sleep";
        return fname;
    }

    // And each atomic step on a pointer is one whose order it chooses: `kind` as calx_sched.c has it.
    std::string sched_atomic(const std::string& pointer, int kind) const {
        return sched_ ? "cx_sched_atomic((const void*)" + pointer + ", " + std::to_string(kind) + ", sizeof(*" + pointer + ")); " : std::string();
    }

    // 1 = std.hint.likely, 2 = std.hint.unlikely, 3/4/5 = std.memory.fence_{acquire,release,seq_cst},
    // 6 = std.memory.uninit, 7 = std.hint.spin.
    int hint_builtin(const Item* f) const {
        const Item* g = f->origin ? f->origin : f;
        if (!g->module) return 0;
        const Path& m = g->module->name;
        if (m.parts.size() != 2 || text(m.parts[0]) != "std") return 0;
        std::string_view mod = text(m.parts[1]);
        std::string_view n = text(g->name);
        if (mod == "hint") {
            if (n == "likely") return 1;
            if (n == "unlikely") return 2;
            if (n == "spin") return 7;
        } else if (mod == "memory") {
            if (n == "fence_acquire") return 3;
            if (n == "fence_release") return 4;
            if (n == "fence_seq_cst") return 5;
            if (n == "uninit") return 6;
        }
        return 0;
    }

    bool is_uninit_call(const Expr* e) const {
        while (e && (e->kind == ExprKind::block || e->kind == ExprKind::unsafe_block) &&
               e->block && e->block->stmts.empty() && e->block->tail) {
            e = e->block->tail;
        }
        return e && e->kind == ExprKind::call && e->call == CallKind::fn && e->item && hint_builtin(e->item) == 6;
    }

    // A block's statements, and its tail as a statement. With `value`, the tail is left out for
    // the caller.
    void stmts(Block* b, bool value) {
        // The copies go around the statements from the block's first loop to its last, once, since
        // whatever reaches a later loop has been through the first.
        std::size_t n = b->stmts.size(), first = n, last = n;
        for (std::size_t i = 0; i < n; i++) {
            if (!loop_stmt(b->stmts[i])) continue;
            if (first == n) first = i;
            last = i;
        }
        bool tail = b->tail && !value;
        bool tail_loop = tail && b->tail->kind == ExprKind::loop;
        if (tail_loop) last = n;
        if (tail_loop && first == n) first = n;
        auto emit_tail = [&] {
            directive(b->tail->span);
            full([&] { expr_stmt(b->tail); });
        };
        if (first > last || (first == n && !tail_loop)) {
            for (Stmt* s : b->stmts) stmt(s);
            if (tail) emit_tail();
        } else {
            for (std::size_t i = 0; i < first; i++) stmt(b->stmts[i]);
            // A loop that gives the view to its own function, as a walk of a tree does, gains
            // nothing from a copy: the call isn't put inline and is given the copy's address, so
            // clang keeps the copy in memory, and each level copies the value in and out. So the
            // view isn't copied if every loop here that names it does that.
            auto names = [&](const Local* l) {
                bool named = false, to_self = false;
                for (std::size_t i = first; i < n && i <= last; i++) {
                    if (!stmt_names(b->stmts[i], l)) continue;
                    named = true;
                    if (!loop_stmt(b->stmts[i])) continue;
                    if (!given_to_self(b->stmts[i], l)) return true;
                    to_self = true;
                }
                if (tail_loop && expr_names(b->tail, l)) {
                    named = true;
                    if (!given_to_self(b->tail, l)) return true;
                    to_self = true;
                }
                return named && !to_self;
            };
            around_loop(names, [&] {
                for (std::size_t i = first; i < n && i <= last; i++) stmt(b->stmts[i]);
                if (tail_loop) emit_tail();
            });
            for (std::size_t i = last + 1; i < n; i++) stmt(b->stmts[i]);
            if (tail && !tail_loop) emit_tail();
        }
        if (!value) drops(b->drops);
    }

    // --- ownership (D76) ---------------------------------------------------------------------------

    // What matching a pattern takes: the tests, all of which must hold, and the names it binds,
    // each with the C for its value.
    struct Match {
        std::vector<std::string> tests;
        std::vector<std::pair<Local*, std::string>> binds;
        std::vector<const Type*> bind_types;
    };

    // The new values a statement only looks at, which live until it ends. Each is declared zeroed
    // before the statement, so dropping one that never got its value is safe.
    struct Temp {
        std::string name;
        const Type* type;
        const Expr* literal = nullptr;  // a list literal, whose elements may be on the stack
    };
    struct Frame {
        std::vector<Temp> temps;
        std::vector<std::string> buffers;  // where those elements are, each declared as it is in C

        bool empty() const { return temps.empty() && buffers.empty(); }
    };

    // Declares what a frame's statement needs, in front of it.
    void declare_temps(const Frame& f) {
        for (const std::string& b : f.buffers) line(b);
        for (const Temp& t : f.temps) line(ctype(t.type) + " " + t.name + " = " + zero(t.type) + ";");
    }

    // Emits a statement in its own frame: its temporaries are declared before it and dropped
    // after it. The statement goes straight into the function's text, and the declarations, when
    // it has any, in front of it after: most have none, and a string of its own for each grew
    // from nothing every time (CLX-240).
    void full(const std::function<void()>& body) {
        frames_.emplace_back();
        std::uint32_t saved_want_file = want_file_;
        std::uint32_t saved_want_line = want_line_;
        std::size_t at = out_.size();
        body();
        Frame f = std::move(frames_.back());
        frames_.pop_back();
        if (f.empty()) return;
        std::string decls = capture([&] { declare_temps(f); });
        // Inserting temp declarations before `body()` shifts C's line counter down, so restore
        // `body()`'s source line if `body()` didn't already begin with its own `#line`.
        if (opt_.line_directives && saved_want_file != kNoFile &&
            (out_.size() <= at || out_.compare(at, 6, "#line ") != 0)) {
            decls += "#line " + std::to_string(saved_want_line) + "\n";
        }
        out_.insert(at, decls);
        for (const std::string& d : temp_drops(f)) line(d);
    }

    // What drops a frame's temporaries, the last one first. One that only gives a `Copy` value an
    // address has nothing to drop.
    std::vector<std::string> temp_drops(const Frame& f) {
        std::vector<std::string> out;
        for (auto it = f.temps.rbegin(); it != f.temps.rend(); ++it) {
            if (it->literal && on_stack(it->literal)) {
                if (std::string d = drop_elements(it->type, it->name); !d.empty()) out.push_back(d);
            } else if (!is_copy(it->type)) {
                out.push_back(drop_fn(it->type) + "(&" + it->name + ");");
            }
        }
        return out;
    }

    // --- list literals on the stack --------------------------------------------------------------
    //
    // `f([a, b])`, `for x in [a, b]` and `let xs: List<T> = [a, b]` with an `xs` that never moves
    // make lists that nothing keeps (`Expr::stays`). Their elements are in a buffer declared with
    // the name or the temporary that holds the list, or, when they're all constants, in a table
    // that's part of the program. So nothing is allocated, and dropping one drops its elements.

    // As large as all of a function's buffers get together, so many literals don't take the stack
    // that a function needs to call itself deep.
    static constexpr std::size_t kStackListsBytes = 256;

    // Whether each element of the list literal `e` is a constant that `const_list_elem` writes.
    static bool plain_constants(const Expr* e) {
        const Type* t = e->type->elem;
        return std::all_of(e->parts->elems.begin(), e->parts->elems.end(), [&](const Expr* x) {
            if (x->type != t) return false;
            if (x->has_bits) return true;
            return x->kind == ExprKind::string_lit && x->parts->interpolations.empty() &&
                   (t->kind == TypeKind::string || t->kind == TypeKind::str);
        });
    }

    // Whether the elements of the list literal `e` are on the stack or in a table. The first ones a
    // function has get its room on the stack, and each keeps the answer it got.
    bool on_stack(const Expr* e) {
        if (!e->stays) return false;
        auto [it, first] = on_stack_.try_emplace(e, false);
        if (!first) return it->second;
        if (plain_constants(e)) return it->second = true;
        std::size_t n = e->parts->elems.size() * std::max<std::size_t>(approx_bytes(e->type->elem), 1);
        n = (n + 7) / 8 * 8;  // as `aligned` places it
        if (n > stack_left_) return false;
        stack_left_ -= n;
        return it->second = true;
    }

    // What aligns such an array of `el` as memory from `cx_alloc` is, for unsafe code that reads a
    // list of bytes as something larger.
    static std::string aligned(const std::string& el) { return "_Alignas(8) _Alignas(" + el + ") "; }

    // What drops the elements of the list `at`, and leaves its memory; or nothing when they're `Copy`.
    std::string drop_elements(const Type* t, const std::string& at) {
        if (is_copy(t->elem)) return {};
        return "for (cx_usize cx_i = 0; cx_i < " + at + ".len; cx_i++) " + drop_fn(t->elem) + "(&" + at + ".ptr[cx_i]);";
    }

    // --- memory kept from one pass of a loop to the next (`Local::kept_in`) ------------------------

    void start_keeps(const Slice<Local*>& ls) {
        for (Local* l : ls) line(ctype(l->type) + " " + local_name(l) + " = " + zero(l->type) + ";");
    }

    // What holds the memory never has elements, only room for them.
    void end_keeps(const Slice<Local*>& ls) {
        for (Local* l : ls) {
            std::string k = local_name(l);
            line("cx_free(" + k + ".ptr, " + k + ".cap" + (l->type->kind == TypeKind::string ? "" : " * sizeof(*" + k + ".ptr)") + ");");
            if (spots_) note("cx_free(", notes_, {nullptr, l});
        }
    }

    // The end of a pass: `l`'s memory goes back to what holds it, unless it's large.
    void keep(Local* l) {
        std::string n = local_name(l), k = local_name(l->kept_in);
        if (l->type->kind == TypeKind::string) {
            line("cx_keep_String(&" + k + ", &" + n + ");");
            return;
        }
        if (std::string d = drop_elements(l->type, n); !d.empty()) line(d);
        line(k + ".cap = " + n + ".cap;");
        line(k + ".ptr = (" + ctype(l->type->elem) + "*)cx_keep(" + n + ".ptr, &" + k + ".cap, sizeof(*" + n + ".ptr));");
    }

    // A condition, with its own temporaries dropped once it's worked out.
    std::string condition_expr(Expr* e) {
        frames_.emplace_back();
        std::string c = expr(e);
        Frame f = std::move(frames_.back());
        frames_.pop_back();
        if (f.empty()) return c;
        std::string s = "({ ", r = tmp();
        for (const std::string& b : f.buffers) s += b + " ";
        for (const Temp& t : f.temps) s += ctype(t.type) + " " + t.name + " = " + zero(t.type) + "; ";
        s += "cx_bool " + r + " = " + c + "; ";
        for (const std::string& d : temp_drops(f)) s += d + " ";
        return s + r + "; })";
    }

    // Drops the locals in `ls`, in that order. A list whose elements are on the stack drops only
    // them, and nothing when they're views (CLX-314).
    // At the end of a pass of a loop, `pass`, the memory of a list each pass starts empty waits for
    // the next one.
    void drops(const Slice<Local*>& ls, bool pass = true) {
        for (Local* l : ls) {
            std::size_t since = notes_, at = out_.size();
            drop_local(l, pass);
            if (spots_ && out_.size() > at) note(std::string_view(out_).substr(at), since, {nullptr, l});
        }
    }

    void drop_local(Local* l, bool pass) {
        if (l->stack_parts && l->stack_parts->kind == ExprKind::array_lit && on_stack(l->stack_parts)) {
            if (std::string d = drop_elements(l->type, local_name(l)); !d.empty()) line(d);
            return;
        }
        if (pass && l->kept_in) {
            keep(l);
            return;
        }
        if (l->stack_parts && l->stack_parts->kind != ExprKind::array_lit) {
            std::string n = local_name(l);
            if (!views_parts(l->stack_parts))
                line("for (cx_usize cx_i = 0; cx_i < " + n + ".len; cx_i++) cx_drop_String(&" + n + ".ptr[cx_i]);");
            return;
        }
        line(drop_fn(l->type) + "(&" + local_name(l) + ");");
    }

    // Before leaving early: the temporaries of the statements being left, from frame `from` in.
    void exit_drops(std::size_t from, const Slice<Local*>& ls, bool pass = false) {
        for (std::size_t i = frames_.size(); i-- > from;) {
            for (const std::string& d : temp_drops(frames_[i])) line(d);
        }
        drops(ls, pass);
    }

    bool exit_needs_drops(std::size_t from, const Slice<Local*>& ls) const {
        if (!ls.empty()) return true;
        for (std::size_t i = from; i < frames_.size(); i++) {
            if (!frames_[i].temps.empty()) return true;
        }
        return false;
    }

    // A new value kept for the statement: `(*(t = v, &t))`, a place that lasts until it ends.
    std::string temp_of(Expr* e) {
        std::string t = tmp();
        frames_.back().temps.push_back({t, e->type, e->stays ? e : nullptr});
        return "(*(" + t + " = " + expr_value(e) + ", &" + t + "))";
    }

    // Zeroes the parts of the value at `at` that a pattern binds, so dropping the value frees only
    // the rest.
    void zero_bound(const Match& m) {
        for (const auto& [l, v] : m.binds) {
            if (!is_copy(l->type)) line(v + " = " + zero(l->type) + ";");
        }
    }

    int inert_variant(const Type* t) const {
        if (!t || t->kind != TypeKind::enum_ || !t->has_data || !t->item) return -1;
        const Slice<VariantDecl>& vs = t->item->variants;
        for (std::size_t i = 0; i < vs.size(); i++) {
            bool inert = true;
            for (const Type* x : vs[i].types) {
                if (!is_copy(x)) {
                    inert = false;
                    break;
                }
            }
            if (inert) return static_cast<int>(i);
        }
        return -1;
    }

    std::string empty_state(const Type* t, const std::string& p, bool exact_zero = false) {
        if (t->kind == TypeKind::optional) return opt_clear(t, p);
        if (t->kind == TypeKind::enum_ && t->has_data && t->item) {
            if (exact_zero) return "__builtin_memset(&(" + p + "), 0, sizeof(" + p + "))";
            const Slice<VariantDecl>& vs = t->item->variants;
            int i = inert_variant(t);
            if (i >= 0) return p + ".tag = " + int_const(t->repr, vs[i].tag);

            std::size_t smallest = 0;
            std::size_t best = 0;
            bool found = false;
            for (std::size_t j = 0; j < vs.size(); j++) {
                if (vs[j].types.empty()) continue;
                std::size_t bytes = 0;
                for (const Type* x : vs[j].types) bytes += approx_bytes(x);
                if (!found || bytes < best) {
                    smallest = j;
                    best = bytes;
                    found = true;
                }
            }
            if (found) {
                std::string v = std::to_string(smallest);
                return p + ".tag = " + int_const(t->repr, vs[smallest].tag) + "; __builtin_memset(&(" + p + ").u.v" + v +
                       ", 0, sizeof((" + p + ").u.v" + v + "))";
            }
        }
        return p + " = " + zero(t);
    }

    // A pattern takes the bound parts and drops the rest.
    void take_apart(const Match& m, const std::string& at, const Type* t, const Pattern* p, bool exact_zero = false,
                    const std::string& unwrap_base = {}, bool dead_after = false, bool unwrap_niche = false) {
        std::string clear_unwrap = unwrap_niche ? unwrap_base + ".v.ptr = 0;" : unwrap_base + ".has = 0;";
        auto fallback = [&] {
            zero_bound(m);
            line(drop_fn(t) + "(&" + at + ");");
            line(at + " = " + zero(t) + ";");
            if (!unwrap_base.empty() && !dead_after) line(clear_unwrap);
        };

        for (const auto& [l, v] : m.binds) {
            if (v == at && !is_copy(l->type)) {
                if (!dead_after) {
                    if (!unwrap_base.empty()) line(clear_unwrap);
                    else line(empty_state(t, at, exact_zero) + ";");
                }
                return;
            }
        }

        if (t->kind == TypeKind::optional && p->kind == PatternKind::variant && p->type->kind == TypeKind::optional) {
            std::string inner = at + ".v";
            bool bound = false;
            for (const auto& [l, v] : m.binds) {
                if (is_copy(l->type)) continue;
                if (v == inner) bound = true;
                else {
                    fallback();
                    return;
                }
            }
            if (bound) {
                if (!dead_after) line(opt_clear(t, at) + ";");
            } else {
                line(drop_fn(t) + "(&" + at + ");");
                if (!dead_after) line(opt_clear(t, at) + ";");
            }
            if (!unwrap_base.empty() && !dead_after) line(clear_unwrap);
            return;
        }

        if (t->kind == TypeKind::enum_ && t->has_data && p->type->kind == TypeKind::enum_ &&
            (p->kind == PatternKind::variant || p->kind == PatternKind::record)) {
            const Slice<VariantDecl>& vs = t->item->variants;
            const VariantDecl& v = vs[p->variant];
            std::vector<std::pair<const Type*, std::string>> fields;
            for (std::size_t k = 0; k < v.types.size(); k++) {
                if (is_copy(v.types[k])) continue;
                fields.emplace_back(v.types[k], at + ".u.v" + std::to_string(p->variant) + "." + variant_field(t, p->variant, k));
            }
            for (const auto& [l, place] : m.binds) {
                bool direct = false;
                for (const auto& field : fields) direct = direct || place == field.second;
                if (!is_copy(l->type) && !direct) {
                    fallback();
                    return;
                }
            }
            for (const auto& [field_type, field] : fields) {
                bool bound = false;
                for (const auto& [l, place] : m.binds) {
                    if (!is_copy(l->type) && place == field) {
                        bound = true;
                        break;
                    }
                }
                if (!bound) line(drop_fn(field_type) + "(&" + field + ");");
            }
            if (!dead_after) line(empty_state(t, at, exact_zero) + ";");
            if (!unwrap_base.empty() && !dead_after) line(clear_unwrap);
            return;
        }

        fallback();
    }

    void stmt(Stmt* s) {
        if (spots_) {
            std::size_t since = notes_, at = out_.size();
            stmt_plain(s);
            if (out_.size() > at) note(std::string_view(out_).substr(at), since, {nullptr, nullptr, s});
            return;
        }
        stmt_plain(s);
    }

    void stmt_plain(Stmt* s) {
        directive(s->span);
        switch (s->kind) {
            case StmtKind::let: {
                if (s->pattern->kind == PatternKind::wildcard && !s->else_ && !s->else_block) {
                    full([&] { discard(s->value, s->drop_value); });
                    break;
                }
                if (s->else_ || s->else_block || s->pattern->kind != PatternKind::binding) {
                    full([&] { let_pattern(s); });
                    break;
                }
                Local* l = s->local;
                if (!l || l->type->kind == TypeKind::error || s->value->type->kind == TypeKind::never) {
                    full([&] { expr_stmt(s->value); });
                    break;
                }
                if (l->stack_parts == s->value && s->value->parts->split_first) {
                    // Its parts go in a buffer declared with it, where the split puts them (CLX-314).
                    stack_parts_ = {s->value, tmp()};
                    line("cx_String " + stack_parts_.second + "[" + std::to_string(s->value->parts->split_first) + "];");
                }
                if (is_uninit_call(s->value)) {
                    line(ctype(l->type) + " " + local_name(l) + ";");
                    stack_parts_ = {};
                    break;
                }
                Local* source = s->value->kind == ExprKind::name ? s->value->local : nullptr;
                bool placed = placed_.count(l) != 0;
                bool can_alias = source && s->value->moves && l->owns && !placed && !l->stack_parts && !s->value->own_view &&
                                 ctype(l->type) == ctype(source->type) && aliasable_source(source, local_name(source));
                std::string alias_to = can_alias ? local_name(source) : std::string();
                full([&] {
                    if (branches_in_place(s->value, l->type) && !l->kept_in) {
                        // Each branch gives the local its value, with no temporary between. It goes by a
                        // pointer, since a branch can have a local of the same name, as in `err(p) => p`.
                        std::string r = local_name(l);
                        if (!placed) {
                            std::string at = tmp(), t = ctype(l->type);
                            line(t + " " + r + ";");
                            line(t + "* const " + at + " = &" + r + ";");
                            r = "(*" + at + ")";
                        }
                        if (s->value->kind == ExprKind::match) match_arms(s->value, &r, l->type);
                        else branch_chain(s->value, l->type, r);
                        return;
                    }
                    std::string initial = value(s->value, l->type);
                    if (can_alias && initial == alias_to) aliases_[l] = alias_to;
                    else if (l->kept_in) {
                        std::string k = local_name(l->kept_in);
                        line(ctype(l->type) + " " + local_name(l) + " = " + k + ";");
                        line(k + " = " + initial + ";");
                    } else line((placed ? "" : ctype(l->type) + " ") + local_name(l) + " = " + initial + ";");
                });
                if (!l->is_var && !l->reassigned && !l->mutated) {
                    std::uint64_t m = 0;
                    if (expr_max_u64(s->value, m)) local_max_[l] = m;
                    if (const Local* owner = len_call_owner(s->value)) len_of_[l] = owner;
                }
                stack_parts_ = {};
                break;
            }
            case StmtKind::assign: full([&] { assign(s); }); break;
            case StmtKind::expr: full([&] { expr_stmt(s->value); }); break;
            case StmtKind::return_:
            case StmtKind::fail: ret(s); break;
            case StmtKind::break_: {
                std::string id = std::to_string(s->loop_id);
                std::size_t from = loop_frames_.count(s->loop_id) ? loop_frames_[s->loop_id] : frames_.size();
                if (s->value && s->value->type->kind != TypeKind::unit && s->value->type->kind != TypeKind::never) {
                    full([&] { line("cx_lv" + id + " = " + value(s->value, s->value->type) + ";"); });
                } else if (s->value) {
                    full([&] { expr_stmt(s->value); });
                }
                exit_drops(from, s->drops);
                line("goto cx_brk" + id + ";");
                break;
            }
            case StmtKind::continue_: {
                std::size_t from = loop_frames_.count(s->loop_id) ? loop_frames_[s->loop_id] : frames_.size();
                exit_drops(from, s->drops, true);
                std::string suf = (s->loop_id == cont_suffix_loop_) ? cont_suffix_ : std::string();
                line("goto cx_cont" + std::to_string(s->loop_id) + suf + ";");
                break;
            }
            case StmtKind::while_: {
                std::string id = std::to_string(s->loop_id);
                line("{");
                indent_++;
                start_keeps(s->keeps);
                std::string cond;
                in_loop(s->span, [&] { cond = condition_expr(s->cond); });
                line("while (" + cond + ") {");
                indent_++;
                loop_frames_[s->loop_id] = frames_.size();
                in_loop(s->span, [&] { stmts(s->body, false); });
                line("cx_cont" + id + ":;");
                fuel_tick();
                indent_--;
                line("}");
                line("cx_brk" + id + ":;");
                end_keeps(s->keeps);
                indent_--;
                line("}");
                break;
            }
            case StmtKind::for_:
                // The range and step are evaluated once. Only the body can reuse a reciprocal.
                full([&] { in_loop(s->body->span, [&] { s->is_parallel ? parallel_loop(s) : for_loop(s); }); });
                break;
            default: line("/* unsupported statement */"); break;
        }
    }

    // --- a call of itself as the last thing a function does ---------------------------------------
    //
    // `return walk(node.left!.value, n + 1)` in `walk` gives the parameters their next values and
    // starts the function again, in a release build. Clang does the same for a call whose result
    // it keeps in one register, but an optional or a struct comes back in parts, which it puts
    // together again after the call, so the call stays, and with it the function is never inlined.

    // The call `s` returns, if the function can start again in place of it, or null.
    Expr* self_call(const Stmt* s) const {
        if (!opt_.release || opt_.fuel || opt_.plugin_stack || opt_.plugin_interrupt || s->kind != StmtKind::return_ || !s->value) {
            return nullptr;
        }
        const Item* f = fn_;
        if (copying_ || in_par_body_ || f->is_closure || f->track_caller || f->is_unsafe || f->isolate) return nullptr;
        switch (f->result_type->kind) {
            case TypeKind::optional: case TypeKind::struct_: case TypeKind::tuple: case TypeKind::enum_: break;
            default: return nullptr;
        }
        Expr* e = s->value;
        if (f->result_type->is_result) {
            // `return try f()`: what the call gives is what this one does, an error too.
            if (e->kind != ExprKind::try_ || e->item || !e->parts->exit_drops.empty() || s->convert) return nullptr;
            e = e->lhs;
        }
        if (e->kind != ExprKind::call || (e->call != CallKind::fn && e->call != CallKind::method) || e->item != f) return nullptr;
        if (exit_needs_drops(0, s->drops)) return nullptr;
        for (std::size_t i = 0; i < f->params.size(); i++) {
            const Expr* x = e->ordered_args[i];
            const Local* l = f->params[i].local;
            if (l->is_view ? !outlives_turn(x) : !(same_param(x, l) || !holds_address(l->type))) return nullptr;
            if (!l->is_view || !is_copy(x->type)) continue;
            // `sequence` passes a copy of one that another argument changes, and that's this turn's.
            for (Expr* y : e->ordered_args) if (y != x && disturbs(y, x)) return nullptr;
        }
        // Unsafe code can keep the address of a local the call then reads.
        return has_unsafe(f->body) ? nullptr : e;
    }

    static bool same_param(const Expr* x, const Local* l) {
        return (x->kind == ExprKind::name || x->kind == ExprKind::self) && x->ref == Ref::local && x->local == l && !x->temp && !x->str_view;
    }

    // Whether the place `x` is the caller's memory or on the heap, not one of this turn's locals.
    static bool outlives_turn(const Expr* x) {
        if (!is_place(x) || x->temp || x->str_view || x->parts->to_dyn) return false;
        for (; x->kind != ExprKind::name && x->kind != ExprKind::self; x = x->lhs) {
            if (x->temp) return false;
            // Nothing is dropped as the function returns, so what a local still leads to on the
            // heap is someone else's.
            if (x->kind == ExprKind::index && x->lhs->type->kind == TypeKind::list && !x->lhs->type->shared) {
                const Expr* root = x;
                while (root->kind != ExprKind::name && root->kind != ExprKind::self) root = root->lhs;
                return !root->local->stack_parts;
            }
        }
        return x->local->is_param && x->local->is_view;
    }

    // Whether a value of type `t` can hold an address of a local. What isn't known to be free of
    // them might.
    static bool holds_address(const Type* t, int depth = 0) {
        if (!t || depth > 8) return true;
        switch (t->kind) {
            case TypeKind::unit: case TypeKind::bool_: case TypeKind::int_: case TypeKind::char_: case TypeKind::rune:
            case TypeKind::float_: case TypeKind::simd: case TypeKind::string: case TypeKind::handle:
                return false;
            case TypeKind::list: case TypeKind::optional: case TypeKind::array: return holds_address(t->elem, depth + 1);
            case TypeKind::tuple:
                for (const Type* x : t->elems) if (holds_address(x, depth + 1)) return true;
                return false;
            case TypeKind::struct_:
                if (!t->item) return true;
                for (const FieldDecl& f : t->item->fields) if (holds_address(f.resolved, depth + 1)) return true;
                return false;
            case TypeKind::enum_:
                if (!t->has_data) return false;
                if (!t->item) return true;
                for (const VariantDecl& v : t->item->variants) {
                    for (const Type* x : v.types) if (holds_address(x, depth + 1)) return true;
                }
                return false;
            default: return true;
        }
    }

    static bool has_unsafe(Expr* e) {
        if (e->kind == ExprKind::unsafe_block) return true;
        bool v = false;
        each_child(e, [&](Expr* x) { v = v || has_unsafe(x); }, [&](Block* b) { v = v || has_unsafe(b); });
        return v;
    }

    static bool has_unsafe(Block* b) {
        bool v = false;
        each_child(b, [&](Expr* x) { v = v || has_unsafe(x); }, [&](Block* c) { v = v || has_unsafe(c); });
        return v;
    }

    // The parameters' next values, all worked out before any is changed, and the jump to the start.
    std::string next_turn(const std::string& decls, const std::vector<std::string>& v) {
        std::string s = "{ " + decls, sets;
        for (std::size_t i = 0; i < v.size(); i++) {
            const Local* l = fn_->params[i].local;
            std::string name = local_name(l);
            if (v[i] == name || v[i] == "&(*" + name + ")") continue;
            std::string t = tmp();
            s += (l->is_view ? (l->mode == ParamMode::mut ? "" : "const ") + pointee(l->type) + "*" : ctype(l->type)) + " " + t + " = " +
                 v[i] + "; ";
            // A view the loops copy starts again from the parameter, as at the function's start.
            bool copied = false;
            for (const Copy& c : copies_) copied = copied || c.local == l;
            sets += (copied ? "cx_in_" : "") + name + " = " + t + "; ";
        }
        starts_again_ = true;
        return s + sets + "goto cx_top; }";
    }

    // `return`: its value, then what's dropped, then the jump.
    void ret(Stmt* s) {
        if (Expr* e = self_call(s)) {
            // An argument can need a temporary that's dropped after the call.
            std::uint32_t t = tmp_;
            frames_.emplace_back();
            const Expr* outer = std::exchange(again_, e);
            std::string next = fn_call(e);
            again_ = outer;
            bool plain = frames_.back().empty();
            frames_.pop_back();
            if (plain) {
                line(next);
                return;
            }
            tmp_ = t;
        }
        if (s->value && s->value->type->kind == TypeKind::never) {
            full([&] { expr_stmt(s->value); });
            return;
        }
        Type* rt = fn_->result_type;
        // `return f()` in a generic instance whose result is `()`: the call runs, and the
        // function returns nothing.
        Expr* given = s->value;
        if (given && s->kind == StmtKind::return_ && given->type->kind == TypeKind::unit) {
            full([&] { expr_stmt(given); });
            given = nullptr;
        }
        frames_.emplace_back();
        std::string body = capture([&] {
            if (!given && !rt->is_result) {
                exit_drops(0, s->drops);
                write_back();
                line("return;");
            } else {
                // Worked out first, since it can need temporaries of its own. In a function that
                // can fail, `return v` gives back `ok(v)` and `fail e` gives back `err(e)`.
                std::string v;
                if (rt->is_result) {
                    std::uint32_t i = s->kind == StmtKind::fail ? 1 : 0;
                    std::vector<std::string> parts;
                    if (given && s->convert) {
                        // `fail "text"` in a function that fails with `Error` (CLX-95).
                        if (uses_) uses_->add_fn(s->convert);
                        std::string x = value(given, given->type);
                        parts.push_back(call_hand(s->convert, {x.c_str()}));
                    } else if (given) {
                        parts.push_back(value(given, rt->item->variants[i].types[0]));
                    }
                    v = variant_value(rt, i, parts);
                } else {
                    v = value(given, rt);
                }
                // The value is worked out before a copied view is written back, since it can
                // change the copy.
                if (exit_needs_drops(0, s->drops) || (copying_ && !in_par_body_)) {
                    std::string r = tmp();
                    line(ctype(fn_->result_type) + " " + r + " = " + v + ";");
                    exit_drops(0, s->drops);
                    write_back();
                    line("return " + r + ";");
                } else {
                    line("return " + v + ";");
                }
            }
        });
        Frame f = std::move(frames_.back());
        frames_.pop_back();
        bool braces = !f.empty();
        if (braces) {
            line("{");
            indent_++;
            declare_temps(f);
            std::string pad(4, ' ');
            std::string shifted;
            std::size_t start = 0;
            while (start < body.size()) {
                std::size_t end = body.find('\n', start);
                if (end == std::string::npos) end = body.size();
                std::string ln = body.substr(start, end - start);
                shifted += (ln.empty() || ln[0] == '#' ? "" : pad) + ln + "\n";
                start = end + 1;
            }
            out_ += shifted;
            indent_--;
            line("}");
        } else {
            out_ += body;
        }
    }

    // `let _ = e` and `_ = e`: worked out, and dropped if it's a new value that owns memory.
    void discard(Expr* v, bool drop) {
        if (!drop) {
            std::string x = expr(v);
            if (v->type->kind == TypeKind::never || v->type->kind == TypeKind::unit) line(x + ";");
            else line("(void)(" + x + ");");
            return;
        }
        std::string t = tmp();
        line("{ " + ctype(v->type) + " " + t + " = " + value(v, v->type) + "; " + drop_fn(v->type) + "(&" + t + "); }");
    }

    // Alignment in bytes of a C-emitted Calx type (1, 2, 4, or 8) on the target, for packing struct fields.
    std::size_t type_align(const Type* t, int depth = 0) const {
        if (!t || depth > 16) return 8;
        switch (t->kind) {
            case TypeKind::bool_: return 1;
            case TypeKind::char_: return 2;
            case TypeKind::rune: return 4;
            case TypeKind::int_: {
                int b = t->is_usize ? bits_of(t) : (t->bits ? t->bits : 64);
                return b <= 8 ? 1 : b <= 16 ? 2 : b <= 32 ? 4 : 8;
            }
            case TypeKind::float_: return t->bits <= 32 ? 4 : 8;
            case TypeKind::simd: return simd_bytes(t);
            case TypeKind::enum_: {
                std::size_t a = t->repr ? type_align(t->repr, depth + 1) : 1;
                if (t->has_data && t->item) {
                    for (const VariantDecl& v : t->item->variants) {
                        for (const Type* x : v.types) {
                            a = std::max(a, type_align(x, depth + 1));
                            if (a >= 32) return 32;
                        }
                    }
                }
                return a;
            }
            case TypeKind::optional: return type_align(t->elem, depth + 1);
            case TypeKind::array: return type_align(t->elem, depth + 1);
            case TypeKind::tuple: {
                std::size_t a = 1;
                for (const Type* x : t->elems) {
                    a = std::max(a, type_align(x, depth + 1));
                    if (a >= 32) return 32;
                }
                return a;
            }
            case TypeKind::struct_: {
                if (!t->item) return 1;
                std::size_t a = 1;
                for (const FieldDecl& f : t->item->fields) {
                    a = std::max(a, type_align(f.resolved, depth + 1));
                    if (a >= 32) return 32;
                }
                return a;
            }
            default: return opt_.ptr32 ? 4 : 8;
        }
    }

    template <typename GetType>
    std::vector<std::size_t> align_order(std::size_t count, GetType get_type) const {
        std::vector<std::size_t> idx(count);
        for (std::size_t i = 0; i < count; i++) idx[i] = i;
        if (count > 1) {
            std::stable_sort(idx.begin(), idx.end(), [&](std::size_t a, std::size_t b) {
                return type_align(get_type(a)) > type_align(get_type(b));
            });
        }
        return idx;
    }

    std::vector<std::size_t> field_layout(const Type* t) const {
        if (t && t->item && t->item->repr_c) {
            std::vector<std::size_t> idx(t->item->fields.size());
            for (std::size_t i = 0; i < idx.size(); i++) idx[i] = i;
            return idx;
        }
        return align_order(t && t->item ? t->item->fields.size() : 0,
                           [&](std::size_t i) { return t->item->fields[i].resolved; });
    }

    // Conservative lower-bound size estimate in bytes for deciding when a read-only `Copy`
    // element in `for x in xs` should be viewed through a `const T*` instead of copied each pass.
    static std::size_t approx_bytes(const Type* t, int depth = 0) {
        if (!t || depth > 6) return 0;
        switch (t->kind) {
            case TypeKind::bool_: case TypeKind::char_: return 1;
            case TypeKind::rune: return 4;
            case TypeKind::int_: case TypeKind::float_: return t->is_usize ? 8 : (t->bits ? t->bits / 8 : 8);
            case TypeKind::simd: return simd_bytes(t);
            case TypeKind::pointer: case TypeKind::fn_: case TypeKind::handle: return 8;
            case TypeKind::str: return 16;
            case TypeKind::array: return t->length * approx_bytes(t->elem, depth + 1);
            case TypeKind::tuple: {
                std::size_t sum = 0;
                for (const Type* e : t->elems) sum += approx_bytes(e, depth + 1);
                return sum;
            }
            case TypeKind::list: return is_single_ptr_box(t) ? 8 : 24;
            case TypeKind::optional: return is_niche_opt(t) ? 8 : 8 + approx_bytes(t->elem, depth + 1);
            case TypeKind::struct_: {
                if (!t->item) return 0;
                std::size_t sum = 0;
                for (const FieldDecl& f : t->item->fields) {
                    std::size_t n = approx_bytes(f.resolved, depth + 1);
                    sum = t->item->c_union ? std::max(sum, n) : sum + n;
                    if (sum > 64) return sum;
                }
                return sum;
            }
            case TypeKind::enum_: {
                if (!t->item || !t->has_data) return 4;
                std::size_t best = 0;
                for (const VariantDecl& v : t->item->variants) {
                    std::size_t vs = 0;
                    for (const Type* x : v.types) vs += approx_bytes(x, depth + 1);
                    if (vs > best) best = vs;
                }
                return 8 + best;
            }
            default: return 24;
        }
    }

    // --- loops that go round a small table ---

    // How many turns `for (i, b) in data.enumerate() { let at = i % 8 .. }` takes to come round to
    // the same `at`: 2, 4, 8 or 16, or 0 for a loop that doesn't, or whose body is too big to
    // repeat. clang doesn't look for this. Written as blocks of that many turns, with a loop for
    // those left over, each turn of a block has a constant for `i % 8`, so its checks go, and turns
    // that don't wait for each other become vector code.
    static unsigned round_turns(const Stmt* s) {
        const Local* count = s->local;
        if (s->rev || s->step) return 0;
        if (s->enumerate) {
            const Pattern* p = s->pattern;
            if (!p || p->kind != PatternKind::tuple || p->elems.size() != 2 || p->elems[0]->kind != PatternKind::binding) return 0;
            count = p->elems[0]->local;
        } else if (s->value->kind != ExprKind::range || s->value->inclusive || !s->value->lhs || !s->value->lhs->has_bits) {
            return 0;
        }
        if (!count || count->is_var) return 0;
        unsigned turns = 0, size = 0;
        if (!round_block(s->body, count, turns, size)) return 0;
        return turns && size * turns <= 640 ? turns : 0;
    }

    // Adds what `b` holds to `size`, and the most turns a remainder of `count` in it takes to
    // `turns`. False for code that isn't plain arithmetic on variables and elements.
    static bool round_block(const Block* b, const Local* count, unsigned& turns, unsigned& size) {
        if (!b) return true;
        for (const Stmt* s : b->stmts) {
            if (s->drop_old || s->drop_value || s->else_ || s->else_block) return false;
            switch (s->kind) {
                case StmtKind::let: case StmtKind::expr: break;
                case StmtKind::assign:
                    if (!round_expr(s->target, count, turns, size)) return false;
                    break;
                default: return false;
            }
            if (!round_expr(s->value, count, turns, size)) return false;
        }
        return round_expr(b->tail, count, turns, size);
    }

    static bool round_expr(const Expr* e, const Local* count, unsigned& turns, unsigned& size) {
        if (!e) return true;
        size++;
        if (e->has_bits) return true;
        if (e->temp) return false;
        switch (e->kind) {
            case ExprKind::int_lit: case ExprKind::float_lit: case ExprKind::char_lit: case ExprKind::bool_lit: case ExprKind::name:
            case ExprKind::self:
                return true;
            case ExprKind::unary: case ExprKind::field: return round_expr(e->lhs, count, turns, size);
            case ExprKind::index:
                if (e->lhs->type->kind != TypeKind::list && e->lhs->type->kind != TypeKind::array) return false;
                return round_expr(e->lhs, count, turns, size) && round_expr(e->rhs, count, turns, size);
            case ExprKind::binary:
                if (e->lhs->kind == ExprKind::name && e->lhs->ref == Ref::local && e->lhs->local == count && e->rhs->has_bits &&
                    (e->op == Op::rem || e->op == Op::bit_and)) {
                    std::uint64_t n = e->rhs->const_bits + (e->op == Op::bit_and ? 1 : 0);
                    if ((n == 2 || n == 4 || n == 8 || n == 16) && n > turns) turns = static_cast<unsigned>(n);
                }
                return round_expr(e->lhs, count, turns, size) && round_expr(e->rhs, count, turns, size);
            case ExprKind::if_:
                return !e->parts->let_pattern && round_expr(e->cond, count, turns, size) && round_block(e->block, count, turns, size) &&
                       round_expr(e->parts->else_, count, turns, size);
            case ExprKind::block: return round_block(e->block, count, turns, size);
            case ExprKind::call:
                if (e->call != CallKind::convert) return false;
                return round_expr(e->args[0].value, count, turns, size);
            default: return false;
        }
    }

    void for_loop(Stmt* s) {
        std::string id = std::to_string(s->loop_id);
        Type* elem = s->elem_type;
        std::string var = s->local ? local_name(s->local) : "";
        Expr* it = s->value;
        line("{");
        indent_++;
        start_keeps(s->keeps);
        loop_frames_[s->loop_id] = frames_.size();
        // With `enumerate`, each pass pairs a count with what the loop goes over (CLX-101): the
        // passes, counted after `continue`'s label, or with `enumerate().rev()` the element's own
        // index, which `count` is set to below.
        Type* item_t = s->enumerate ? s->item_type : elem;
        std::string count;
        if (s->enumerate == 1) {
            count = tmp();
            line("cx_usize " + count + " = 0;");
        }
        // With `--fuel`, a loop that goes a number of turns known as it starts, which nothing in
        // its body can leave early, is charged them all then, rather than a tick a turn, which
        // would keep clang from vectorizing it. It runs out at the same count, only before the
        // first turn rather than during the last (CLX-6).
        // With `--plugin-interrupt`, such a loop goes in batches of `CX_POLL_TICKS` turns, each a
        // plain loop clang can vectorize, and looks at the host's flag between them.
        bool charge = opt_.fuel && !may_exit(s->body);
        bool charged = false;
        unsigned turns = opt_.release && !opt_.wasm32 && !opt_.fuel && !s->iter_mut ? round_turns(s) : 0;
        std::string unroll = turns ? "#pragma clang loop unroll_count(" + std::to_string(turns) + ")" : "";
        std::string more;  // in such a loop, whether another batch follows
        // Begins the batches, and a batch, of the loop over `k` in `from..to`, `left` turns of which
        // are to come.
        auto batches = [&](const std::string& ct, const std::string& k, const std::string& from, const std::string& to,
                           const std::string& left) {
            std::string end = tmp(), last = s->rev ? from : to;
            more = k + (s->rev ? " > " : " < ") + last;
            line(ct + " " + k + " = " + (s->rev ? to : from) + ";");
            line("while (" + more + ") {");
            indent_++;
            line("const " + ct + " " + end + " = (cx_u64)" + left + " > CX_POLL_TICKS ? (" + ct + ")(" + k + (s->rev ? " - " : " + ") +
                 "CX_POLL_TICKS) : " + last + ";");
            // What clang needs to know to leave out the bounds checks it would in one loop.
            line("__builtin_assume(" + end + (s->rev ? " >= " : " <= ") + last + ");");
            if (s->rev) {
                line("while (" + k + " > " + end + ") {");
                indent_++;
                line(k + "--;");
                indent_--;
            } else {
                line("for (; " + k + " < " + end + "; " + k + "++) {");
            }
        };
        auto cont = [&](const char* suf = "") {
            line("cx_cont" + id + suf + ":;");
            if (!charged) fuel_tick();
            if (s->enumerate == 1) line(count + "++;");
        };
        // Binds the pattern to `item`, the element's value, which may have effects to run when
        // nothing binds it.
        auto bind_item = [&](const std::string& item, bool effects) {
            std::string v = item;
            if (s->enumerate) {
                std::string held = tmp();
                line(ctype(item_t) + " " + held + " = " + item + ";");
                v = "((" + ctype(elem) + "){ .f0 = " + count + ", .f1 = " + held + " })";
            }
            if (!var.empty()) {
                line(ctype(elem) + " " + var + " = " + v + ";");
            } else if (s->pattern->kind != PatternKind::wildcard) {
                // `for (a, b) in pairs`: the checker made sure the pattern matches every element.
                Match m;
                walk(s->pattern, v, m);
                bind(m);
            } else if (effects && !s->enumerate) {
                line("(void)" + v + ";");
            }
        };
        if (it->kind == ExprKind::range) {
            Type* rt = item_t;
            std::string k = tmp(), lo = tmp(), hi = tmp(), st;
            std::string ct = ctype(rt), ut = rt->is_usize ? "cx_usize" : "cx_u" + std::to_string(rt->bits);
            line(ct + " " + lo + " = " + value(it->lhs, rt) + ";");
            line(ct + " " + hi + " = " + value(it->rhs, rt) + ";");
            if (s->step) {
                st = tmp();
                line(ct + " " + st + " = " + value(s->step, rt) + ";");
                line("if (__builtin_expect(" + st + " <= 0, 0)) cx_panic_text(" + location(s->step->span) +
                     ", \"the step of `step_by` must be above 0\");");
            }
            // The distance from `lo` to `k`, which can't overflow as unsigned: `k` is never below `lo`.
            // Each difference is cast back, since C works out a narrower one as an `int`.
            auto diff = [&](const std::string& a, const std::string& b) {
                return "((" + ut + ")((" + ut + ")" + a + " - (" + ut + ")" + b + "))";
            };
            std::string from_lo = diff(k, lo);
            if (s->enumerate == 2) count = "(cx_usize)" + (s->step ? "(" + from_lo + " / (" + ut + ")" + st + ")" : from_lo);
            std::string go = it->inclusive ? lo + " <= " + hi : lo + " < " + hi;
            if (charge && !s->step && !it->inclusive) {
                line("if (" + lo + " < " + hi + ") " + fuel_charge(diff(hi, lo)));
                charged = true;
            }
            bool iv_signed = rt->kind == TypeKind::int_ && !is_unsigned_int(rt);
            bool can_version = !s->rev && !s->step && !it->inclusive && !s->enumerate &&
                               !(charged && opt_.plugin_interrupt) && !turns &&
                               s->local && !s->local->reassigned && rt->kind == TypeKind::int_ &&
                               is_versionable_body(s->body);
            bool added_max = false;
            bool added_bound = false;
            const Local* static_owner = nullptr;
            if (s->local && !s->enumerate && !s->local->reassigned && is_unsigned_int(rt) &&
                it->lhs->has_bits && it->lhs->const_bits == 0) {
                if (it->rhs->has_bits) {
                    if (!it->inclusive && it->rhs->const_bits > 0) {
                        local_max_[s->local] = it->rhs->const_bits - 1;
                        added_max = true;
                    } else if (it->inclusive) {
                        local_max_[s->local] = it->rhs->const_bits;
                        added_max = true;
                    }
                } else if (!it->inclusive) {
                    const Local* owner = len_call_owner(it->rhs);
                    if (!owner && it->rhs->kind == ExprKind::name && it->rhs->ref == Ref::local && it->rhs->local) {
                        auto lf = len_of_.find(it->rhs->local);
                        if (lf != len_of_.end()) owner = lf->second;
                    }
                    if (owner && ((!owner->mutated && !owner->reassigned && owner->mode != ParamMode::mut) ||
                                  list_len_unmodified_in(s->body, owner))) {
                        loop_bounded_by_[s->local] = owner;
                        static_owner = owner;
                        added_bound = true;
                    }
                }
            }
            VersionPlan vp;
            if (can_version) vp = plan_loop_versioning(s->body, s->local, static_owner, lo, hi, iv_signed);
            if (!vp.unchecked.empty()) {
                // Speculative loop versioning + affine BCE + restrict pointer hoisting:
                // check all hoisted affine bounds once before the loop so the fast loop runs
                // with zero per-element bounds checks and cached pointers (unlocking AVX2).
                auto emit_fast_loop = [&] {
                    std::unordered_map<const Local*, std::string> added_ptrs;
                    for (const VersionedList& vl : vp.lists) {
                        if (!vl.hoist_ptr) continue;
                        std::string p = tmp();
                        bool is_mut = vl.local->is_var || vl.local->mode == ParamMode::mut || vl.local->mutated;
                        bool can_restrict = is_mut && (!fn_ || !fn_->is_closure) && !vl.local->type->shared;
                        std::string elem_ct = ctype(vl.local->type->elem);
                        line(elem_ct + (can_restrict ? "* restrict " : "* ") + p + " = (" + vl.place_c + ").ptr;");
                        hoisted_list_ptrs_[vl.local] = p;
                        added_ptrs[vl.local] = p;
                    }
                    for (const Expr* e : vp.unchecked) unchecked_indices_.insert(e);
                    std::uint32_t saved_cl = cont_suffix_loop_;
                    std::string saved_cs = cont_suffix_;
                    cont_suffix_loop_ = s->loop_id;
                    cont_suffix_ = "_f";
                    line(ct + " " + k + " = " + lo + ";");
                    line("for (; " + k + " < " + hi + "; " + k + "++) {");
                    indent_++;
                    bind_item(k, false);
                    stmts(s->body, false);
                    cont("_f");
                    indent_--;
                    line("}");
                    cont_suffix_loop_ = saved_cl;
                    cont_suffix_ = saved_cs;
                    for (const Expr* e : vp.unchecked) unchecked_indices_.erase(e);
                    for (const auto& [loc_k, _] : added_ptrs) hoisted_list_ptrs_.erase(loc_k);
                };
                if (vp.guards.empty()) {
                    // All bounds already statically proven; hoist pointers with zero duplication.
                    emit_fast_loop();
                } else {
                    std::string cond = lo + " >= " + hi + " || (";
                    for (std::size_t gi = 0; gi < vp.guards.size(); gi++) {
                        if (gi) cond += " && ";
                        cond += vp.guards[gi];
                    }
                    cond += ")";
                    line("if (__builtin_expect(" + cond + ", 1)) {");
                    indent_++;
                    auto saved_aliases = aliases_;
                    auto saved_max = local_max_;
                    auto saved_len = len_of_;
                    emit_fast_loop();
                    aliases_ = std::move(saved_aliases);
                    local_max_ = std::move(saved_max);
                    len_of_ = std::move(saved_len);
                    indent_--;
                    line("} else {");
                    indent_++;
                    line(ct + " " + k + " = " + lo + ";");
                    line("for (; " + k + " < " + hi + "; " + k + "++) {");
                    indent_++;
                    bind_item(k, false);
                    stmts(s->body, false);
                    cont();
                    indent_--;
                    line("}");
                    indent_--;
                    line("}");
                }
                if (added_max) local_max_.erase(s->local);
                if (added_bound) loop_bounded_by_.erase(s->local);
            } else {
                if (charged && opt_.plugin_interrupt) {
                    batches(ct, k, lo, hi, s->rev ? diff(k, lo) : diff(hi, k));
                } else if (!s->rev && !s->step && !it->inclusive) {
                    line(ct + " " + k + " = " + lo + ";");
                    bool whole = turns && !s->enumerate && it->lhs->has_bits && it->lhs->const_bits <= 1024 && it->lhs->const_bits % turns == 0;
                    if (whole) {
                        std::string at = tmp(), end = tmp(), size = std::to_string(turns);
                        line(ct + " " + end + " = " + hi + " > " + lo + " ? (" + ct + ")(" + hi + " & ~(" + ct + ")" + std::to_string(turns - 1) + ") : " + lo + ";");
                        line("for (; " + k + " < " + end + "; " + k + " += " + size + ") for (" + ct + " " + at + " = 0; " + at + " < " + size + "; " + at + "++) {");
                        indent_++;
                        bind_item("((" + ct + ")(" + k + " + " + at + "))", false);
                        stmts(s->body, false);
                        indent_--;
                        line("}");
                    } else if (turns) {
                        line(unroll);
                    }
                    line("for (; " + k + " < " + hi + "; " + k + "++) {");
                } else if (!s->rev) {
                    // `a..=MAX` and a step stop without stepping past the end.
                    line(ct + " " + k + " = " + lo + ";");
                    line("if (" + go + ") for (;;) {");
                } else if (!s->step && !it->inclusive) {
                    line(ct + " " + k + " = " + hi + ";");
                    line("while (" + k + " > " + lo + ") {");
                    indent_++;
                    line(k + "--;");
                    indent_--;
                } else {
                    // Down from the last value it reaches: `hi`, or with a step the last whole step.
                    std::string last = hi;
                    if (s->step) {
                        std::string dist = it->inclusive ? diff(hi, lo) : "((" + ut + ")(" + diff(hi, lo) + " - 1))";
                        last = "(" + ct + ")((" + ut + ")" + lo + " + " + dist + " / (" + ut + ")" + st + " * (" + ut + ")" + st + ")";
                    }
                    line(ct + " " + k + " = " + go + " ? " + last + " : " + lo + ";");
                    line("if (" + go + ") for (;;) {");
                }
                indent_++;
                bind_item(k, false);
                stmts(s->body, false);
                if (added_max) local_max_.erase(s->local);
                if (added_bound) loop_bounded_by_.erase(s->local);
                cont();
                if (!s->rev && s->step) {
                    line("if (" + diff(hi, k) + (it->inclusive ? " < " : " <= ") + "(" + ut + ")" + st + ") break;");
                    line(k + " += " + st + ";");
                } else if (!s->rev && it->inclusive) {
                    line("if (" + k + " == " + hi + ") break;");
                    line(k + "++;");
                } else if (s->rev && (s->step || it->inclusive)) {
                    line("if (" + k + " == " + lo + ") break;");
                    line(k + " -= " + (s->step ? st : "1") + ";");
                }
                indent_--;
                line("}");
                if (!more.empty()) {
                    line("if (" + more + ") cx_plugin_poll();");
                    indent_--;
                    line("}");
                }
            }
        } else if (s->iter_next) {
            // Over an `Iterator`: `next` until it gives `none`. Each value is the pass's own, dropped
            // at its end unless the body moved it, or at once when nothing names it (CLX-101).
            Type* at = it->type;
            if (s->hidden) line(InOrder() << ctype(at) << " " << local_name(s->hidden) << " = " << value(it, at) << ";");
            std::string o = tmp();
            line("for (;;) {");
            indent_++;
            line(ctype(s->iter_next->type) + " " + o + " = " + expr(s->iter_next) + ";");
            line("if (!" + opt_has(s->iter_next->type, o) + ") break;");
            bind_item(o + ".v", false);
            if (s->pattern->kind == PatternKind::wildcard && !is_copy(item_t)) line(drop_fn(item_t) + "(&" + o + ".v);");
            stmts(s->body, false);
            drops(s->pass_drops);
            cont();
            indent_--;
            line("}");
        } else {
            Type* at = it->type;
            bool list = at->kind == TypeKind::list;
            std::string arr = tmp(), i = tmp();
            // A split's separator, the other list in a zip or either end of a sorted range can
            // replace the collection. Save its indexes in order, but find it after the arguments.
            Expr* r = s->range_of;
            Expr* first = r ? r->lhs : (s->text_sep ? s->text_sep : s->zip_with);
            Expr* last = r ? r->rhs : nullptr;
            bool delay = (first || last) && is_place(it) && place_root_local(it) &&
                         ((first && disturbs(first, it)) || (last && disturbs(last, it)));
            std::vector<const Expr*> keys;
            if (delay) {
                std::vector<Operand> later;
                if (first) later.push_back({first, first->type});
                if (last) later.push_back({last, last->type});
                std::string decls;
                hold_indexes(it, later, decls, keys);
                if (!decls.empty()) line(decls);
            } else if (s->iter_mut) {
                // `for x in mut xs`: the place, worked out once. Nothing but `x` reaches it in the
                // body, so its length and memory stay as they are (D116).
                line(ctype(at) + "* " + arr + " = &" + place(it) + ";");
            } else if (s->hidden) {
                line(InOrder() << ctype(at) << " " << local_name(s->hidden) << " = " << value(it, at) << ";");
                line("const " + ctype(at) + "* " + arr + " = &" + local_name(s->hidden) + ";");
            } else if (is_place(it) && !effects(it)) {
                line("const " + ctype(at) + "* " + arr + " = &" + place(it) + ";");
            } else if (const_array(it)) {
                line("const " + ctype(at) + "* " + arr + " = &" + const_value(it) + ";");
            } else {
                std::string val = tmp();
                line(ctype(at) + " " + val + " = " + value(it, at) + ";");
                line("const " + ctype(at) + "* " + arr + " = &" + val + ";");
            }
            std::string sep, arr2, lo, hi;
            if (s->text_sep) {
                sep = tmp();
                line("cx_str " + sep + " = " + text_view(s->text_sep) + ";");
            }
            if (Expr* z = s->zip_with) {
                Type* zt = z->type;
                arr2 = tmp();
                if (is_place(z) && !effects(z)) {
                    line("const " + ctype(zt) + "* " + arr2 + " = &" + place(z) + ";");
                } else {
                    std::string val = tmp();
                    line(ctype(zt) + " " + val + " = " + value(z, zt) + ";");
                    line("const " + ctype(zt) + "* " + arr2 + " = &" + val + ";");
                }
            }
            if (r && r->lhs) {
                lo = tmp();
                std::string key;
                if (str_key(at)) {
                    key = text_before(r->lhs, r->rhs);
                } else if (Expr* k = r->lhs; r->rhs && !is_copy(k->type) && can_copy(k->type) && is_place(k) && !k->temp && disturbs(r->rhs, k)) {
                    // The end can free what the start owns.
                    std::string decls;
                    key = kept_copy({k, k->type}, decls);
                    line(decls);
                } else {
                    key = lookup_value(k, at);
                }
                line(lookup_ctype(at) + " " + lo + " = " + key + ";");
            }
            if (r && r->rhs) {
                hi = tmp();
                line(lookup_ctype(at) + " " + hi + " = " + lookup_value(r->rhs, at) + ";");
            }
            if (delay) {
                line("const " + ctype(at) + "* " + arr + " = &" + place(it) + ";");
                for (const Expr* k : keys) held_indexes_.erase(k);
            }
            std::string elem_at;
            bool bins = false;  // two loops: a Java table bin by bin, then along each bin, or a table a group at a time
            if (s->text_iter == BMethod::split || s->text_iter == BMethod::lines || s->text_iter == BMethod::split_whitespace) {
                // Each part is found as the loop goes, a view of the text's bytes: a `str`, or a
                // `String` with the capacity that says it doesn't own them, so it's never freed and
                // `copy` copies it. The loop can't change the text, so the views stay good.
                std::string src = tmp(), pos = tmp(), part = tmp(), next;
                line("cx_str " + src + " = {(const cx_u8*)" + arr + "->ptr, " + arr + "->len};");
                if (s->text_iter == BMethod::split) {
                    next = "cx_text_split_next(" + src + ", " + sep + ", &" + pos + ", &" + part + ")";
                } else {
                    next = std::string(s->text_iter == BMethod::lines ? "cx_text_lines_next(" : "cx_text_words_next(") + src + ", &" + pos +
                           ", &" + part + ")";
                }
                line("cx_usize " + pos + " = 0;");
                line("cx_str " + part + ";");
                line("while (" + next + ") {");
                indent_++;
                // A `str`'s bytes are a literal's, so its parts are too: a capacity of 0, shared
                // for free when they're copied, as a literal's `String` is.
                bind_item("((cx_String){(cx_u8*)" + part + ".ptr, " + part + ".len, " +
                              (at->kind == TypeKind::str ? "0" : "CX_VIEW_CAP") + "})",
                          false);
                stmts(s->body, false);
                cont();
                indent_--;
                line("}");
                line("cx_brk" + id + ":;");
                end_loop(s);
                indent_--;
                line("}");
                return;
            }
            if (s->text_iter != BMethod::none) {
                // Decoded as the loop goes. Text is always UTF-8, so nothing is checked. A rune past
                // U+FFFF is two UTF-16 units, so `chars` keeps the second for the next pass.
                std::string next;
                if (s->text_iter == BMethod::to_bytes) {
                    // `for b in s.to_bytes()`: the bytes where they are, with no list made (CLX-307).
                    line("for (cx_usize " + i + " = 0; " + i + " < " + arr + "->len;) {");
                    next = "((const cx_u8*)" + arr + "->ptr)[" + i + "++]";
                } else if (s->text_iter == BMethod::runes) {
                    line("for (cx_usize " + i + " = 0; " + i + " < " + arr + "->len;) {");
                    next = "cx_utf8_next(" + arr + "->ptr, &" + i + ")";
                } else {
                    std::string low = tmp();
                    line("cx_char " + low + " = 0;");
                    line("for (cx_usize " + i + " = 0; " + i + " < " + arr + "->len || " + low + ";) {");
                    next = "cx_utf16_next(" + arr + "->ptr, &" + i + ", &" + low + ")";
                }
                indent_++;
                bind_item(next, true);
                stmts(s->body, false);
                cont();
                indent_--;
                line("}");
                line("cx_brk" + id + ":;");
                end_loop(s);
                indent_--;
                line("}");
                return;
            }
            if (is_table(at) && at->table == TableKind::fastutil) {
                // In fastutil's order: the key 0 first, in slot `n`, then the last slot to the
                // first (D107).
                elem_at = arr + "->slots[" + i + "]";
                if (int_keys(at)) {
                    line("for (cx_u32 " + i + " = " + arr + "->slots ? " + arr + "->n + 1 : 0; " + i + "-- > 0;) {");
                    indent_++;
                    line("if (" + i + " == " + arr + "->n ? !" + arr + "->zero : " + slot_key(at, elem_at) + " == 0) continue;");
                } else {
                    line("for (cx_u32 " + i + " = " + arr + "->slots ? " + arr + "->n : 0; " + i + "-- > 0;) {");
                    indent_++;
                    line("if (!" + arr + "->hash[" + i + "]) continue;");
                }
            } else if (is_table(at) && at->table == TableKind::java) {
                // In Java's order (D105), or along the order the keys went in where it's kept,
                // as one bin.
                std::string b = tmp(), o = tmp();
                elem_at = arr + "->nodes[" + i + "].v";
                line("for (cx_u32 " + b + " = 0; " + b + " < (" + arr + "->order ? 1u : " + arr + "->cap); " + b + "++) {");
                indent_++;
                line("for (cx_i32 " + o + " = 0, " + i + " = " + arr + "->order ? (" + arr + "->order[0] ? " + arr + "->order[2] : -1) : cx_jt_first(" +
                     arr + "->heads[" + b + "]); " + i + " >= 0; " + i + " = " + arr + "->order ? (++" + o + " < " + arr + "->order[0] ? " + arr +
                     "->order[2 + " + o + "] : -1) : " + arr + "->nodes[" + i + "].next) {");
                indent_++;
                bins = true;
            } else if (is_table(at) && at->table == TableKind::sorted) {
                if (uses_) uses_->add_table(at);
                // In key order, along the leaves, from where a range starts and until it ends (D112).
                std::string lf = sorted_leaf(at), l = tmp(), from = tmp();
                std::string key_at = l + "->k[" + i + "]";
                elem_at = at->kind == TypeKind::map ? "((" + ctype(at->entry) + "){ .f0 = " + key_at + ", .f1 = " + l + "->v[" + i + "] })" : key_at;
                if (s->map_values) elem_at = l + "->v[" + i + "]";
                // As Java's `subMap` throws and Rust's `range` panics.
                if (r && r->lhs && r->rhs) {
                    line("if (__builtin_expect(" + sorted_less(at, hi, lo) + ", 0)) cx_panic_range(" + location(r->span) + ");");
                }
                if (r && r->lhs) {
                    line("cx_u32 " + from + ";");
                    line("const " + lf + "* " + l + " = " + ctype(at) + "_seek(" + arr + ", " + lo + ", &" + from + ");");
                } else {
                    line("cx_u32 " + from + " = 0;");
                    line("const " + lf + "* " + l + " = (const " + lf + "*)" + arr + "->first;");
                }
                line("for (; " + l + "; " + l + " = " + l + "->next, " + from + " = 0) {");
                indent_++;
                line("for (cx_u32 " + i + " = " + from + "; " + i + " < " + l + "->n; " + i + "++) {");
                indent_++;
                if (r && r->rhs) {
                    std::string k = sorted_look(at, key_at);
                    line("if (" + (r->inclusive ? sorted_less(at, hi, k) : "!" + sorted_less(at, k, hi)) + ") goto cx_brk" + id + ";");
                }
                bins = true;
            } else if (is_table(at) && at->table == TableKind::linked) {
                // Along the list, in the order the keys went in (D109). An empty table has no list.
                std::string link = tmp();
                elem_at = own_slot(at, arr + "->", i);
                line("const cx_u32* " + link + " = " + arr + "->mask ? " + links(arr + "->") + " : 0;");
                line("for (cx_usize " + i + " = " + link + " ? (cx_usize)" + link + "[1] - 1 : CX_NOT_FOUND; " + i + " != CX_NOT_FOUND; " + i +
                     " = (cx_usize)" + link + "[2 * " + i + " + 3] - 1) {");
                indent_++;
            } else if (is_table(at)) {
                // Slot by slot, a group of 16 control bytes at a time, so finding the full slots
                // takes no branch per slot: the order depends only on the hashes and what was done
                // to the table, so it's the same in every run (D56).
                std::string g = tmp(), bits = tmp();
                elem_at = own_slot(at, arr + "->", i);
                line("for (cx_usize " + g + " = 0; " + g + " <= " + arr + "->mask; " + g + " += CX_GROUP) {");
                indent_++;
                line("for (cx_u32 " + bits + " = cx_group_full(" + arr + "->ctrl + " + g + "); " + bits + "; " + bits + " &= " + bits +
                     " - 1) {");
                indent_++;
                line("cx_usize " + i + " = " + g + " + (cx_usize)__builtin_ctz(" + bits + ");");
                bins = true;
            } else if (at->kind == TypeKind::slot_map) {
                if (uses_) uses_->add_slots(at);
                // Slot by slot, past the free ones, whose generations are even (CLX-69).
                elem_at = arr + "->ptr[" + i + "].v";
                line("for (cx_usize " + i + " = 0; " + i + " < " + arr + "->len; " + i + "++) {");
                indent_++;
                line("if (!(" + arr + "->ptr[" + i + "].gen & 1)) continue;");
            } else if (at->kind == TypeKind::deque) {
                // From the first element to the end of the buffer, then on from its start: at most
                // two runs, each a plain loop (D110).
                std::string g = tmp(), n = tmp(), end = tmp();
                elem_at = arr + "->ptr[" + i + "]";
                line("for (cx_usize " + g + " = " + arr + "->head, " + n + " = " + arr + "->len; " + n + "; " + g + " = 0) {");
                indent_++;
                line("cx_usize " + end + " = " + arr + "->cap - " + g + " < " + n + " ? " + arr + "->cap : " + g + " + " + n + ";");
                line(n + " -= " + end + " - " + g + ";");
                line("for (cx_usize " + i + " = " + g + "; " + i + " < " + end + "; " + i + "++) {");
                indent_++;
                bins = true;
            } else {
                // A list or an array, forwards or backwards (CLX-101), beside another with `zip`.
                std::string n = tmp(), p = tmp();
                if (list && s->iter_mut) {
                    line(ctype(item_t) + "* " + p + " = " + arr + "->ptr;");
                    elem_at = p + "[" + i + "]";
                } else {
                    elem_at = arr + (list ? "->ptr[" : "->v[") + i + "]";
                }
                line("cx_usize " + n + " = " + (list ? arr + "->len" : std::to_string(at->length)) + ";");
                if (s->zip_with) {
                    // The loop stops at the shorter one.
                    Type* zt = s->zip_with->type;
                    bool zlist = zt->kind == TypeKind::list;
                    std::string n2 = zlist ? arr2 + "->len" : std::to_string(zt->length);
                    line("if (" + n2 + " < " + n + ") " + n + " = " + n2 + ";");
                    elem_at = "((" + ctype(item_t) + "){ .f0 = " + elem_at + ", .f1 = " + arr2 + (zlist ? "->ptr[" : "->v[") + i + "] })";
                }
                if (charge) {
                    line(fuel_charge(n));
                    charged = true;
                }
                if (charged && opt_.plugin_interrupt) {
                    batches("cx_usize", i, "0", n, s->rev ? i : "(" + n + " - " + i + ")");
                } else if (s->rev) {
                    line("for (cx_usize " + i + " = " + n + "; " + i + "-- > 0;) {");
                } else {
                    std::string first = "0";
                    if (turns) {
                        first = tmp();
                        std::string at = tmp(), size = std::to_string(turns), passes = count;
                        line("cx_usize " + first + " = 0;");
                        line("for (; " + first + " < (" + n + " & ~(cx_usize)" + std::to_string(turns - 1) + "); " + first + " += " + size +
                             ") for (cx_usize " + at + " = 0; " + at + " < " + size + "; " + at + "++) {");
                        indent_++;
                        line("cx_usize " + i + " = " + first + " + " + at + ";");
                        count = i;
                        bind_item(elem_at, false);
                        stmts(s->body, false);
                        indent_--;
                        line("}");
                        count = passes;
                        if (s->enumerate == 1) line(count + " = " + first + ";");
                    }
                    line("for (cx_usize " + i + " = " + first + "; " + i + " < " + n + "; " + i + "++) {");
                }
                if (s->enumerate == 2) count = i;
                indent_++;
            }
            // `m.values()`: the value of each key's slot, without the key (CLX-71). A sorted
            // table's are beside its keys in the leaf. A String key is handed out as a view
            // (CLX-316).
            if (s->map_values) elem_at = map_value_at(at, elem_at);
            else if (is_table(at)) elem_at = slot_value(at, elem_at);
            // An element that owns memory (or is a large `Copy` aggregate > 32 bytes) is a view in
            // the body, which can't change the collection it's in (moves.cpp borrows `root` for the
            // whole loop), so the name points at it where it is rather than copying it each pass.
            bool in_place = !var.empty() && !s->iter_mut && !s->zip_with && !s->enumerate &&
                            (!s->local || !s->local->is_var) && is_view_type(elem) &&
                            (!is_copy(elem) || approx_bytes(elem) > 32) &&
                            (at->kind == TypeKind::list || at->kind == TypeKind::array || at->kind == TypeKind::deque ||
                             at->kind == TypeKind::slot_map || s->map_values);
            if (!var.empty() && s->iter_mut) {
                // A sorted table's leaves are read through `const` pointers.
                std::string cast = s->map_values ? "(" + ctype(elem) + "*)" : "";
                line(ctype(elem) + "* " + var + " = " + cast + "&" + elem_at + ";");
            } else if (in_place) {
                s->local->is_view = true;
                s->local->mode = ParamMode::read;
                line("const " + ctype(elem) + "* " + var + " = &" + elem_at + ";");
            } else {
                bind_item(elem_at, false);
            }
            stmts(s->body, false);
            cont();
            indent_--;
            line("}");
            if (!more.empty()) line("if (" + more + ") cx_plugin_poll();");
            if (bins || !more.empty()) {
                indent_--;
                line("}");
            }
        }
        line("cx_brk" + id + ":;");
        end_loop(s);
        indent_--;
        line("}");
    }

    // After a loop, any way it ended but by leaving more than the loop.
    void end_loop(Stmt* s) {
        if (s->hidden && s->drop_hidden) {
            Local* one[] = {s->hidden};
            drops(Slice<Local*>({one, 1}), false);
        }
        end_keeps(s->keeps);
    }

    // `parallel for k in a..b { body }`: the body becomes a function of its own, which the runtime
    // calls with chunks of the range, on its threads (D21). The body reaches the locals it uses
    // from outside through a context struct: numbers by value, since the body can't change them,
    // and anything else by pointer. The checker made sure iterations never touch the same memory,
    // so the pointers can be `restrict`, and views are whole and live, as for parameters.
    void parallel_loop(Stmt* s) {
        Type* elem = s->elem_type;
        Expr* it = s->value;
        bool elements = it->kind != ExprKind::range;  // `parallel for x in xs`, or `in mut xs`
        // Over a slot map's values, which are in its slots, by slot, and a table's keys or
        // values, by slot or by Java's bin, as the table has them (CLX-71). An iteration with a free
        // slot or an empty bin does nothing.
        bool slots = elements && it->type->kind == TypeKind::slot_map;
        if (slots && uses_) uses_->add_slots(it->type);
        bool table = elements && is_table(it->type);
        std::string at_type = !elements ? std::string()
                              : slots   ? "struct " + ctype(it->type) + "_slot"
                              : table   ? ctype(it->type)
                                        : ctype(elem);
        std::string id = std::to_string(s->loop_id);
        std::string name = "cx_par_" + std::string(fn_->c_name) + "_" + id;
        std::string ctx_t = "struct " + name + "_c";
        struct Cap {
            Local* l;
            bool by_value;
            std::string type;  // the field's C type
        };
        std::vector<Cap> caps;
        for (const Capture& c : s->captures) {
            Local* l = c.local;
            bool pointer = l->is_view || par_pointers_.count(l);
            bool scalar = l->type->kind == TypeKind::int_ || l->type->kind == TypeKind::float_ ||
                          l->type->kind == TypeKind::simd ||
                          l->type->kind == TypeKind::bool_ || l->type->kind == TypeKind::char_ || l->type->kind == TypeKind::rune;
            if (scalar && !pointer && !c.written) {
                caps.push_back({l, true, ctype(l->type)});
            } else {
                // A view parameter that can't change stays `const`.
                bool read_only = l->is_view && !par_pointers_.count(l) && l->mode != ParamMode::mut;
                caps.push_back({l, false, (read_only ? "const " : "") + ctype(l->type) + "*"});
            }
        }

        // The body's function, emitted out of line with frames of its own.
        std::vector<Frame> outer_frames = std::move(frames_);
        frames_.clear();
        int outer_indent = indent_;
        std::uint32_t outer_emitted_file = emitted_file_;
        std::uint32_t outer_emitted_line = emitted_line_;
        std::uint32_t outer_want_file = want_file_;
        std::uint32_t outer_want_line = want_line_;
        bool outer_mixed = line_files_mixed_;
        emitted_file_ = kNoFile;
        emitted_line_ = 0;
        want_file_ = kNoFile;
        want_line_ = 0;
        line_files_mixed_ = false;
        bool outer_par = in_par_body_;
        in_par_body_ = true;
        std::string fn_text = capture([&] {
            indent_ = 0;
            std::string fields;
            for (const Cap& c : caps) fields += " " + c.type + " " + local_name(c.l) + ";";
            if (elements) fields += std::string(" ") + (s->iter_mut ? "" : "const ") + at_type + "* cx__at;";
            line(ctx_t + " {" + fields + " cx_u64 cx__lo; };");
            directive(s->span);
            line("static void " + name + "(void* cx__v, cx_u64 cx__begin, cx_u64 cx__end) {");
            indent_ = 1;
            line(ctx_t + "* cx__c = (" + ctx_t + "*)cx__v;");
            std::vector<const Local*> pointed;
            for (const Cap& c : caps) {
                std::string v = local_name(c.l);
                if (c.by_value) {
                    line("const " + c.type + " " + v + " = cx__c->" + v + ";");
                } else {
                    line(c.type + " restrict " + v + " = cx__c->" + v + ";");
                    line("CX_VIEW(" + v + ");");
                    if (!c.l->is_view && par_pointers_.insert(c.l).second) pointed.push_back(c.l);
                }
            }
            if (elements) line(std::string(s->iter_mut ? "" : "const ") + at_type + "* restrict cx__at = cx__c->cx__at;");
            line("for (cx_u64 cx__i = cx__begin; cx__i < cx__end; cx__i++) {");
            indent_ = 2;
            loop_frames_[s->loop_id] = frames_.size();
            // A slot map's free slots, whose generations are even, have no value (CLX-69).
            if (slots) line("if (!(cx__at[cx__i].gen & 1)) continue;");
            std::string elem_at = slots ? "cx__at[cx__i].v" : "cx__at[cx__i]";
            Type* tt = it->type;
            bool bin = table && tt->table == TableKind::java;
            if (table && tt->table == TableKind::fastutil) {
                // fastutil's key 0, if it's there, is in slot `n`.
                elem_at = "cx__at->slots[cx__i]";
                if (int_keys(tt)) {
                    line("if (cx__i == cx__at->n ? !cx__at->zero : " + slot_key(tt, elem_at) + " == 0) continue;");
                } else {
                    line("if (!cx__at->hash[cx__i]) continue;");
                }
            } else if (bin) {
                // Along the bin's list or tree.
                line("for (cx_i32 cx__j = cx_jt_first(cx__at->heads[cx__i]); cx__j >= 0; cx__j = cx__at->nodes[cx__j].next) {");
                indent_ = 3;
                elem_at = "cx__at->nodes[cx__j].v";
            } else if (table) {
                // A full slot's control byte has its top bit clear.
                line("if (cx__at->ctrl[cx__i] & 0x80) continue;");
                elem_at = own_slot(tt, "cx__at->", "cx__i");
            }
            if (s->map_values) elem_at = map_value_at(tt, elem_at);
            else if (table) elem_at = slot_value(tt, elem_at);
            if (elements && s->local && s->iter_mut) {
                line(ctype(elem) + "* " + local_name(s->local) + " = &" + elem_at + ";");
            } else if (elements && s->local) {
                line(ctype(elem) + " " + local_name(s->local) + " = " + elem_at + ";");
            } else if (elements && s->pattern->kind != PatternKind::wildcard) {
                Match m;
                walk(s->pattern, elem_at, m);
                bind(m);
            } else if (s->local) {
                line(ctype(elem) + " " + local_name(s->local) + " = (" + ctype(elem) + ")(cx__c->cx__lo + cx__i);");
            }
            stmts(s->body, false);
            line("cx_cont" + id + ":;");
            fuel_tick();
            if (bin) {
                indent_ = 2;
                line("}");
            }
            indent_ = 1;
            line("}");
            indent_ = 0;
            line("}");
            for (const Local* l : pointed) par_pointers_.erase(l);
        });
        in_par_body_ = outer_par;
        helpers_ += fn_text + "\n";
        frames_ = std::move(outer_frames);
        indent_ = outer_indent;
        emitted_file_ = outer_emitted_file;
        emitted_line_ = outer_emitted_line;
        want_file_ = outer_want_file;
        want_line_ = outer_want_line;
        line_files_mixed_ = outer_mixed;

        std::string inits;
        for (const Cap& cap : caps) {
            std::string v = local_name(cap.l);
            bool pointer = cap.l->is_view || par_pointers_.count(cap.l);
            inits += (cap.by_value || pointer ? v : "&" + v) + ", ";
        }
        // `parallel(pool) for`: the runtime's pool, from the `Pool`'s first field (CLX-71).
        std::string run = "cx_parallel(";
        if (s->pool) {
            std::string pl = tmp();
            line("cx_u64 " + pl + " = (" + place(s->pool) + ")" + member(s->pool->type, 0) + ";");
            run = "cx_parallel_on(" + pl + ", ";
        }
        if (elements) {
            // The elements, from the list or array worked out once, by index. Nothing in the body
            // changes it, so its length and memory stay as they are.
            Type* at = it->type;
            bool list = at->kind == TypeKind::list || slots;
            std::string arr = tmp(), c = tmp();
            line("{");
            indent_++;
            line(std::string(s->iter_mut ? "" : "const ") + ctype(at) + "* " + arr + " = &" + place(it) + ";");
            if (table) {
                // Every slot or bin, once there are keys: an empty table may have none.
                std::string n = at->table == TableKind::java      ? "(cx_u64)" + arr + "->cap"
                                : at->table == TableKind::fastutil ? "(cx_u64)" + arr + "->n" + (int_keys(at) ? " + 1" : "")
                                                                   : "(cx_u64)" + arr + "->mask + 1";
                line("if (" + arr + "->len) {");
                indent_++;
                line(ctx_t + " " + c + " = {" + inits + arr + ", 0};");
                line(run + n + ", " + name + ", &" + c + ");");
                indent_--;
                line("}");
                indent_--;
                line("}");
                return;
            }
            std::string n = list ? arr + "->len" : std::to_string(at->length);
            // A slot map with no values has nothing to do, whatever its slots.
            line("if (" + (slots ? arr + "->count" : n) + ") {");
            indent_++;
            line(ctx_t + " " + c + " = {" + inits + arr + (list ? "->ptr" : "->v") + ", 0};");
            line(run + "(cx_u64)" + n + ", " + name + ", &" + c + ");");
            indent_--;
            line("}");
            indent_--;
            line("}");
            return;
        }

        // The loop itself: the range, worked out once, and the call.
        std::string lo = tmp(), hi = tmp(), c = tmp();
        std::string t = ctype(elem);
        line("{");
        indent_++;
        line(t + " " + lo + " = " + value(it->lhs, elem) + ";");
        line(t + " " + hi + " = " + value(it->rhs, elem) + ";");
        line("if (" + lo + (it->inclusive ? " <= " : " < ") + hi + ") {");
        indent_++;
        std::string n = "(cx_u64)" + hi + " - (cx_u64)" + lo;
        if (it->inclusive) {
            std::string count = tmp();
            line("cx_u64 " + count + " = " + n + " + 1;");
            // Only a range over every 64-bit value has 2^64 iterations.
            line("if (" + count + " == 0) { cx_panic_begin(" + location(it->span) +
                 "); cx_print_str((cx_str){(const cx_u8*)\"a `parallel for` can't run 2^64 iterations\", 42}); cx_panic_end(); }");
            n = count;
        }
        line(ctx_t + " " + c + " = {" + inits + "(cx_u64)" + lo + "};");
        line(run + n + ", " + name + ", &" + c + ");");
        indent_--;
        line("}");
        indent_--;
        line("}");
    }

    // An expression whose value isn't used.
    void expr_stmt(Expr* e) {
        switch (e->kind) {
            case ExprKind::if_: if_stmt(e); return;
            case ExprKind::match: match_arms(e, nullptr, nullptr); return;
            case ExprKind::block:
            case ExprKind::unsafe_block:
                line("{");
                indent_++;
                stmts(e->block, false);
                indent_--;
                line("}");
                return;
            case ExprKind::loop: {
                std::string id = std::to_string(e->parts->loop_id);
                bool keeps = !e->block->keeps.empty();
                if (keeps) {
                    line("{");
                    indent_++;
                    start_keeps(e->block->keeps);
                }
                line("for (;;) {");
                indent_++;
                loop_frames_[e->parts->loop_id] = frames_.size();
                in_loop(e->span, [&] { stmts(e->block, false); });
                line("cx_cont" + id + ":;");
                fuel_tick();
                indent_--;
                line("}");
                line("cx_brk" + id + ":;");
                if (keeps) {
                    end_keeps(e->block->keeps);
                    indent_--;
                    line("}");
                }
                return;
            }
            default: break;
        }
        std::string s = expr(e);
        if (!s.empty()) line(s + ";");
    }

    // The element of a list or an array that `b` starts by setting, if finding it is the first thing
    // `b` does that can panic, or null.
    static const Expr* first_element(const Block* b) {
        if (!b || b->stmts.empty()) return nullptr;
        const Stmt* s = b->stmts[0];
        if (s->kind != StmtKind::assign || s->drop_old || s->target->kind != ExprKind::index || s->target->box_value) return nullptr;
        const Expr* x = s->target;
        const Type* t = x->lhs->type;
        if ((t->kind != TypeKind::list && (t->kind != TypeKind::array || x->rhs->has_bits)) || t->shared) return nullptr;
        return same_place(x->lhs, x->lhs) && same_place(x->rhs, x->rhs) ? x : nullptr;
    }

    // Whether `a` and `b` are the same value, made only of locals, their fields and arithmetic that
    // can't panic. Of anything else, whether they're the same isn't known.
    static bool same_place(const Expr* a, const Expr* b) {
        if (a->kind != b->kind || a->type != b->type || a->has_bits != b->has_bits) return false;
        if (a->has_bits) return a->const_bits == b->const_bits;
        switch (a->kind) {
            case ExprKind::name: case ExprKind::self:
                return a->ref == Ref::local && b->ref == Ref::local && a->local == b->local && !a->temp && !b->temp;
            case ExprKind::field: return a->ref == b->ref && a->field_index == b->field_index && same_place(a->lhs, b->lhs);
            case ExprKind::index: return a->box_value && b->box_value && same_place(a->lhs, b->lhs);
            case ExprKind::binary:
                return a->op == b->op && (a->op == Op::add || a->op == Op::sub || a->op == Op::mul) && same_place(a->lhs, b->lhs) &&
                       same_place(a->rhs, b->rhs);
            default: return false;
        }
    }

    void if_stmt(Expr* e) {
        if (e->parts->let_pattern) {
            // `if let p = v`: its names exist only in the first block.
            line("{");
            indent_++;
            std::string at, unwrap_base;
            Match m = let_match(e, at, unwrap_base);
            line("if (" + condition(m) + ") {");
            indent_++;
            bool dead_after = e->let_consumes && consumed_local_dead_after(e->cond, e->parts->hidden, at, unwrap_base);
            const Local* consumed = consumed_root_local(e->cond, e->parts->hidden);
            bool exact_zero = handle_inside(e->cond);
            bind(m, true, false, e->by_mut && handle_inside(e->cond), dead_after, at, e->parts->let_pattern->type, consumed,
                 e->parts->let_pattern, e->parts->hidden && e->let_consumes, exact_zero, unwrap_base);
            if (e->let_consumes)
                take_apart(m, at, e->parts->let_pattern->type, e->parts->let_pattern, exact_zero, unwrap_base, dead_after,
                           !unwrap_base.empty() && is_single_ptr_box(e->parts->let_pattern->type));
            stmts(e->block, false);
            drops(e->parts->let_drops);
            indent_--;
            if (e->parts->else_) {
                line("} else {");
                indent_++;
                if (e->parts->else_->kind == ExprKind::if_) if_stmt(e->parts->else_);
                else stmts(e->parts->else_->block, false);
                indent_--;
            }
            line("}");
            if (e->parts->hidden && e->drop_hidden) line(drop_fn(e->parts->hidden->type) + "(&" + local_name(e->parts->hidden) + ");");
            indent_--;
            line("}");
            return;
        }
        const Expr* place_then = nullptr;
        const Expr* place_else = nullptr;
        if (opt_.release && !opt_.fuel && !opt_.plugin_interrupt && e->parts->else_ && e->parts->else_->kind != ExprKind::if_) {
            place_then = first_element(e->block);
            place_else = first_element(e->parts->else_->block);
        }
        if (place_then && place_else && same_place(place_then->lhs, place_else->lhs) && same_place(place_then->rhs, place_else->rhs)) {
            // `if a[i] <= b[j] { out[k] = a[i] .. } else { out[k] = b[j] .. }`: both check `k` first,
            // each with its own place in the source for the panic, so clang can't see they're one
            // check and keeps the branch. Checked once before it, the rest can become a select.
            std::string c = tmp(), i = tmp(), n = tmp();
            const Type* lt = place_then->lhs->type;
            line("{");
            indent_++;
            line(InOrder() << "cx_bool " << c << " = " << condition_expr(e->cond) << "; cx_usize " << i << " = " << expr(place_then->rhs) << ", " << n << " = " <<
                 (lt->kind == TypeKind::array ? std::to_string(lt->length) + "u" : place(place_then->lhs) + ".len") << ";");
            line("if (__builtin_expect(" + i + " >= " + n + ", 0)) {");
            indent_++;
            for (const Expr* x : {place_then, place_else}) {
                directive(x->span);
                line((x == place_then ? "if (" + c + ") " : "else ") + ("cx_panic_index(" + i + ", " + n + ", " + location(x->rhs->span) + ");"));
            }
            indent_--;
            line("}");
            line("if (" + c + ") {");
            indent_++;
            stmts(e->block, false);
            indent_--;
            line("} else {");
            indent_++;
            stmts(e->parts->else_->block, false);
            indent_--;
            line("}");
            indent_--;
            line("}");
            return;
        }
        line("if (" + condition_expr(e->cond) + ") {");
        indent_++;
        stmts(e->block, false);
        indent_--;
        Expr* el = e->parts->else_;
        while (el) {
            if (el->kind == ExprKind::if_ && el->parts->let_pattern) {
                line("} else {");
                indent_++;
                if_stmt(el);
                indent_--;
                el = nullptr;
            } else if (el->kind == ExprKind::if_) {
                line("} else if (" + condition_expr(el->cond) + ") {");
                indent_++;
                stmts(el->block, false);
                indent_--;
                el = el->parts->else_;
            } else {
                line("} else {");
                indent_++;
                stmts(el->block, false);
                indent_--;
                el = nullptr;
            }
        }
        line("}");
    }

    // --- patterns --------------------------------------------------------------------------------

    // Collects the tests and bindings for matching `p` against the value at `at`, a C place.
    void walk(const Pattern* p, const std::string& at, Match& m) {
        const Type* t = p->type;
        switch (p->kind) {
            case PatternKind::wildcard: return;
            case PatternKind::binding:
                if (p->local) {
                    m.binds.emplace_back(p->local, at);
                    m.bind_types.push_back(t);
                }
                return;
            case PatternKind::literal:
                if (t->kind == TypeKind::str || t->kind == TypeKind::string) {
                    std::string v = t->kind == TypeKind::string ? "cx_sv(" + at + ")" : at;
                    m.tests.push_back("cx_str_eq(" + v + ", " + str_const(literal_text(p->value)) + ")");
                } else {
                    m.tests.push_back(at + " == " + expr(p->value));
                }
                return;
            case PatternKind::range: {
                std::string lo = at + " >= " + expr(p->value);
                std::string hi = at + (p->inclusive ? " <= " : " < ") + expr(p->end);
                // An unsigned range from 0 needs no lower test.
                bool from_zero = !t->is_signed && p->value->const_bits == 0;
                m.tests.push_back(from_zero ? hi : "(" + lo + " && " + hi + ")");
                return;
            }
            case PatternKind::none: m.tests.push_back("!" + opt_has(t, at)); return;
            case PatternKind::variant:
                if (t->kind == TypeKind::optional) {
                    m.tests.push_back(opt_has(t, at));
                    walk(p->elems[0], at + ".v", m);
                    return;
                }
                if (!t->has_data) {
                    m.tests.push_back(at + " == " + int_const(t->repr, t->item->variants[p->variant].tag));
                    return;
                }
                m.tests.push_back(at + ".tag == " + int_const(t->repr, t->item->variants[p->variant].tag));
                for (std::size_t k = 0; k < p->elems.size(); k++) {
                    walk(p->elems[k], at + ".u.v" + std::to_string(p->variant) + "." + variant_field(t, p->variant, k), m);
                }
                return;
            case PatternKind::record:
                if (t->kind == TypeKind::enum_) {
                    m.tests.push_back(at + ".tag == " + int_const(t->repr, t->item->variants[p->variant].tag));
                    for (const FieldPattern& f : p->fields) {
                        walk(f.pattern, at + ".u.v" + std::to_string(p->variant) + "." + variant_field(t, p->variant, f.index), m);
                    }
                    return;
                }
                for (const FieldPattern& f : p->fields) {
                    if (is_panic_type(t) && f.index == prog_.panic_trace_field) {
                        bool need_mut = f.pattern->kind == PatternKind::binding && f.pattern->local &&
                                        (f.pattern->local->is_part_view || f.pattern->local->owns);
                        std::string field = need_mut
                                                ? "(*cx_panic_trace_mut(&(" + at + ").trace, &(" + at + ").raw_trace))"
                                                : "(*cx_panic_trace_read(&(" + at + ").trace, (" + at + ").raw_trace))";
                        walk(f.pattern, field, m);
                    } else {
                        walk(f.pattern, at + member(t, f.index), m);
                    }
                }
                return;
            case PatternKind::tuple:
                for (std::size_t k = 0; k < p->elems.size(); k++) walk(p->elems[k], at + ".f" + std::to_string(k), m);
                return;
            case PatternKind::or_: {
                // The checker made sure no alternative binds a name.
                std::string any;
                for (const Pattern* a : p->elems) {
                    Match sub;
                    walk(a, at, sub);
                    if (sub.tests.empty()) return;  // this alternative always matches
                    any += (any.empty() ? "(" : " || (") + condition(sub) + ")";
                }
                m.tests.push_back("(" + any + ")");
                return;
            }
        }
    }

    static std::string condition(const Match& m) {
        if (m.tests.empty()) return "1";
        std::string c;
        for (std::size_t i = 0; i < m.tests.size(); i++) c += (i ? " && " : "") + m.tests[i];
        return c;
    }

    // True when `e` is a side-effect-free field chain rooted in an immutable `read` view parameter
    // (such as `self`), whose memory stays live and unchanged for the whole function call.
    static bool is_immutable_read_place(const Expr* e) {
        while (e) {
            if (e->kind == ExprKind::field && e->ref != Ref::variant) {
                e = e->lhs;
            } else if (e->kind == ExprKind::name || e->kind == ExprKind::self) {
                return e->local && e->local->is_view && e->local->mode == ParamMode::read;
            } else {
                return false;
            }
        }
        return false;
    }

    bool member_chain_from(const std::string& place, const std::string& root) const {
        if (root.empty() || place.size() <= root.size() || place.compare(0, root.size(), root) != 0) return false;
        auto start = [](char c) {
            return (c >= 'a' && c <= 'z') || (c >= 'A' && c <= 'Z') || c == '_';
        };
        auto rest = [&](char c) { return start(c) || (c >= '0' && c <= '9'); };
        std::size_t i = root.size();
        while (i < place.size()) {
            if (place[i++] != '.' || i == place.size() || !start(place[i])) return false;
            i++;
            while (i < place.size() && rest(place[i])) i++;
        }
        return true;
    }

    bool binding_survives_take_apart(const Match& m, const std::string& at, const Type* t, const Pattern* p,
                                     const std::string& place) const {
        for (const auto& [l, v] : m.binds) {
            if (v == at && !is_copy(l->type)) return true;
        }

        if (t->kind == TypeKind::optional && p->kind == PatternKind::variant && p->type->kind == TypeKind::optional) {
            std::string inner = at + ".v";
            bool bound = false;
            for (const auto& [l, v] : m.binds) {
                if (is_copy(l->type)) continue;
                if (v == inner) bound = true;
                else return false;
            }
            return bound;
        }

        if (t->kind == TypeKind::enum_ && t->has_data && t->item && p->type->kind == TypeKind::enum_ &&
            (p->kind == PatternKind::variant || p->kind == PatternKind::record)) {
            const VariantDecl& variant = t->item->variants[p->variant];
            std::vector<std::string> fields;
            for (std::size_t k = 0; k < variant.types.size(); k++) {
                if (is_copy(variant.types[k])) continue;
                fields.push_back(at + ".u.v" + std::to_string(p->variant) + "." + variant_field(t, p->variant, k));
            }
            for (const auto& [l, v] : m.binds) {
                if (is_copy(l->type)) continue;
                if (std::find(fields.begin(), fields.end(), v) == fields.end()) return false;
            }
            for (const std::string& field : fields) {
                bool bound = false;
                for (const auto& [l, v] : m.binds) {
                    if (!is_copy(l->type) && v == field) {
                        bound = true;
                        break;
                    }
                }
                if (!bound && (place == field || member_chain_from(place, field))) return false;
            }
            return true;
        }

        return false;
    }

    bool hidden_binding_state_preserves_place(const Match& m, const std::string& at, const Type* t,
                                              const std::string& unwrap_base, bool exact_zero) const {
        if (!unwrap_base.empty() && is_single_ptr_box(t)) return false;
        if (!unwrap_base.empty()) {
            for (const auto& [l, v] : m.binds) {
                if (v == at && !is_copy(l->type)) return true;
            }
        }
        if (t->kind == TypeKind::optional) return !is_niche_opt(t);
        return t->kind == TypeKind::enum_ && t->has_data && !exact_zero && inert_variant(t) >= 0;
    }

    // Declares the names a match binds. With `views`, the value matched is in a place that outlives
    // them: a name that owns nothing and isn't `Copy` is a view, which the ownership pass keeps the
    // place from changing or moving under, so it points at its part where it is, as a loop's
    // element does (CLX-197), rather than copying it. An `Entity` of 14 KB was copied twice for
    // each one a scan over a list of them looked at (CLX-508). With `copy_views`, the matched
    // place is rooted in an immutable `read` parameter, so large `Copy` (> 32 B) read-only fields
    // are also viewed through `const T*` instead of copied onto the stack (CLX-595).
    void bind(const Match& m, bool views = false, bool copy_views = false, bool handle_inside_place = false,
              bool dead_after = false, const std::string& at = {}, const Type* at_type = nullptr, const Local* consumed = nullptr,
              const Pattern* pattern = nullptr, bool hidden_consumed = false, bool exact_zero = false,
              const std::string& unwrap_base = {}) {
        for (std::size_t i = 0; i < m.binds.size(); i++) {
            const auto& [l, v] = m.binds[i];
            const Type* bind_type = m.bind_types[i];
            if (dead_after && consumed && at_type && v == at && !is_copy(l->type) && l->owns && !l->is_part_view && !l->is_view &&
                !captured_local(l) && aliasable_source(consumed, at) && ctype(l->type) == ctype(at_type) &&
                ctype(l->type) == ctype(consumed->type)) {
                aliases_[l] = local_name(consumed);
                continue;
            }
            bool pointer_binding = l->is_part_view ||
                                   (views && !l->is_var && is_view_type(l->type) &&
                                    ((!l->owns && !is_copy(l->type)) ||
                                     (copy_views && is_copy(l->type) && approx_bytes(l->type) > 32)));
            bool dead_source = dead_after && consumed && aliasable_source(consumed, local_name(consumed));
            bool hidden_source = hidden_consumed && consumed && consumed->owns && !consumed->reassigned &&
                                 !consumed->is_loop_var && !consumed->is_view && !consumed->is_part_view &&
                                 !captured_local(consumed) && !consumed->stack_parts &&
                                 (dead_after || (at_type && hidden_binding_state_preserves_place(
                                                               m, at, at_type, unwrap_base, exact_zero)));
            if ((dead_source || hidden_source) && pattern && (is_copy(l->type) || l->owns) && !l->is_part_view &&
                !l->is_view && !captured_local(l) && !pointer_binding && ctype(l->type) == ctype(bind_type) &&
                member_chain_from(v, local_name(consumed)) &&
                binding_survives_take_apart(m, at, at_type, pattern, v)) {
                aliases_[l] = v;
                continue;
            }
            // `match mut place`'s names point at their parts, where they are (CLX-233).
            if (l->is_part_view) {
                if (handle_inside_place) handle_part_views_.insert(l);
                line(ctype(l->type) + "* " + local_name(l) + " = &" + v + ";");
            } else if (views && !l->is_var && is_view_type(l->type) &&
                       ((!l->owns && !is_copy(l->type)) || (copy_views && is_copy(l->type) && approx_bytes(l->type) > 32))) {
                l->is_view = true;
                l->mode = ParamMode::read;
                line("const " + ctype(l->type) + "* " + local_name(l) + " = &" + v + ";");
            } else {
                Lowered::Spot at_name;
                at_name.local = l;
                if (!in_temporary(v)) copies_whole(l->type, at_name);
                line(ctype(l->type) + " " + local_name(l) + " = " + v + ";");
            }
        }
    }

    // A place with effects, such as an index worked out by a call, whose value owns memory and is
    // only looked at: its effects run once, for a pointer to it, which names bound from it view it
    // through, rather than a copy of the whole value (CLX-508).
    std::string pointed_place(Expr* v) {
        std::string p = tmp();
        line("const " + ctype(v->type) + "* " + p + " = " + address(v) + ";");
        return "(*" + p + ")";
    }

    // The place `match mut` or `if let ... = mut` matches, found once: a pointer to it, which may
    // come from a table's lookup through a `const` pointer, though the table isn't (CLX-233).
    std::string part_place(Expr* v) {
        std::string p = tmp();
        line(ctype(v->type) + "* " + p + " = (" + ctype(v->type) + "*)" + mut_address(v) + ";");
        return "(*" + p + ")";
    }

    // The value being matched, in a place: the variable itself when reading it can't change
    // anything, or a temporary. Declares the temporary at the current indent.
    std::string scrutinee(Expr* v, bool may_change, Local* hidden) {
        if (hidden) {
            line(InOrder() << ctype(v->type) << " " << local_name(hidden) << " = " << value(v, v->type) << ";");
            return local_name(hidden);
        }
        // A value that owns memory isn't copied: the names bound are views into it, or take it apart.
        bool owning = !is_copy(v->type);
        if ((!may_change || owning) && is_place(v) && !place_has_effects(v)) return place(v);
        if (owning && is_place(v)) return pointed_place(v);
        std::string t = tmp();
        line(ctype(v->type) + " " + t + " = " + value(v, v->type) + ";");
        return t;
    }

    // `if let p = v`. When it unwraps, `v` is an optional and `p` matches its value. `at` is
    // where the value is.
    Match let_match(Expr* e, std::string& at, std::string& unwrap_base) {
        Match m;
        unwrap_base.clear();
        if (e->cond->kind == ExprKind::index && e->cond->map_find) {
            at = found_value(e->cond, m);
            walk(e->parts->let_pattern, at, m);
            return m;
        }
        at = e->by_mut ? part_place(e->cond) : scrutinee(e->cond, false, e->parts->hidden);
        if (e->let_unwraps) {
            m.tests.push_back(opt_has(e->cond->type, at));
            unwrap_base = at;
            at += ".v";
        }
        walk(e->parts->let_pattern, at, m);
        return m;
    }

    // `let (a, b) = t`, `let Shape.Circle(r) = s else { ... }` and `let x = opt else return`.
    void let_pattern(Stmt* s) {
        if (s->value->type->kind == TypeKind::never || s->value->type->kind == TypeKind::error) {
            expr_stmt(s->value);
            return;
        }
        // A temporary, since the names it binds outlive any statement the value could be read in,
        // unless it's a place that owns memory, whose names are views into it.
        std::string t;
        Type* vt = s->value->type;
        Match m;
        std::string at, unwrap_base;
        if (s->value->kind == ExprKind::index && s->value->map_find) {
            t = at = found_value(s->value, m);
        } else if (s->by_mut) {
            t = part_place(s->value);  // `let p = mut place else`: the names point into it (CLX-245)
        } else if (s->hidden) {
            t = local_name(s->hidden);
            line(ctype(vt) + " " + t + " = " + value(s->value, vt) + ";");
        } else if (!is_copy(vt) && is_place(s->value) && !place_has_effects(s->value)) {
            t = place(s->value);
        } else if (!is_copy(vt) && is_place(s->value) && !s->consumes) {
            t = pointed_place(s->value);
        } else {
            t = tmp();
            line(ctype(vt) + " " + t + " = " + value(s->value, vt) + ";");
        }
        if (at.empty()) {
            at = t;
            if (s->let_unwraps) {
                m.tests.push_back(opt_has(s->value->type, t));
                unwrap_base = t;
                at += ".v";
            }
        }
        walk(s->pattern, at, m);
        if ((s->else_ || s->else_block) && !m.tests.empty()) {
            line("if (!(" + condition(m) + ")) {");
            indent_++;
            if (s->else_block) {
                stmts(s->else_block, false);
            } else {
                directive(s->else_->span);
                expr_stmt(s->else_);
            }
            indent_--;
            line("}");
        }
        bool dead_after = s->consumes && consumed_local_dead_after(s->value, s->hidden, at, unwrap_base);
        const Local* consumed = consumed_root_local(s->value, s->hidden);
        bool exact_zero = !s->hidden && !(s->value->kind == ExprKind::index && s->value->map_find) && handle_inside(s->value);
        bind(m, true, false, s->by_mut && handle_inside(s->value), dead_after, at, s->pattern->type, consumed, s->pattern,
             s->hidden && s->consumes, exact_zero, unwrap_base);
        if (s->consumes) {
            take_apart(m, at, s->pattern->type, s->pattern, exact_zero, unwrap_base,
                       dead_after, !unwrap_base.empty() && is_single_ptr_box(s->pattern->type));
        }
    }

    // A `match`'s arms, as an if-chain that jumps to the end after the arm that ran. With `r`, each
    // arm's value goes in it. The last arm needs no test: the checker made sure the arms are
    // exhaustive, and with no guard on the last arm, whatever reaches it matches it.
    void match_arms(Expr* e, const std::string* r, Type* t) {
        bool guards = false;
        for (const MatchArm& a : e->parts->arms) guards = guards || a.guard;
        std::string end = "cx_brk" + std::to_string(e->parts->loop_id);
        line("{");
        indent_++;
        bool copy_views = !e->by_mut && !e->parts->hidden && is_immutable_read_place(e->parts->scrutinee) && !place_has_effects(e->parts->scrutinee);
        std::string at = e->by_mut ? part_place(e->parts->scrutinee) : scrutinee(e->parts->scrutinee, guards && !copy_views, e->parts->hidden);
        bool exact_zero = !e->parts->hidden && handle_inside(e->parts->scrutinee);
        for (std::size_t i = 0; i < e->parts->arms.size(); i++) {
            const MatchArm& arm = e->parts->arms[i];
            bool last = i + 1 == e->parts->arms.size();
            Match m;
            walk(arm.pattern, at, m);
            directive(arm.pattern->span);
            line(last && !arm.guard ? "{" : "if (" + condition(m) + ") {");
            indent_++;
            bool dead_after = arm.consumes && consumed_local_dead_after(e->parts->scrutinee, e->parts->hidden, at);
            const Local* consumed = consumed_root_local(e->parts->scrutinee, e->parts->hidden);
            bind(m, true, copy_views, e->by_mut && handle_inside(e->parts->scrutinee), dead_after, at, e->parts->scrutinee->type, consumed,
                 arm.pattern, e->parts->hidden && arm.consumes, exact_zero);
            if (arm.guard) {
                line("if (" + condition_expr(arm.guard) + ") {");
                indent_++;
            }
            if (arm.consumes)
                take_apart(m, at, e->parts->scrutinee->type, arm.pattern, exact_zero, {}, dead_after);
            directive(arm.body->span);
            if (r && arm.body->type->kind != TypeKind::never) {
                full([&] { line(*r + " = " + value(arm.body, t) + ";"); });
            } else {
                full([&] { expr_stmt(arm.body); });
            }
            drops(arm.drops);
            if (!last || arm.guard) line("goto " + end + ";");
            if (arm.guard) {
                indent_--;
                line("}");
            }
            indent_--;
            line("}");
            if (last && arm.guard) line("__builtin_unreachable();");
        }
        line(end + ":;");
        if (e->parts->hidden && e->drop_hidden) line(drop_fn(e->parts->hidden->type) + "(&" + local_name(e->parts->hidden) + ");");
        indent_--;
        line("}");
    }

    std::string match_value(Expr* e) {
        Type* t = e->type;
        bool has_value = t->kind != TypeKind::never && t->kind != TypeKind::unit;
        std::string r = tmp();
        std::string body = capture([&] {
            indent_++;
            if (has_value) line(ctype(t) + " " + r + ";");
            match_arms(e, has_value ? &r : nullptr, t);
            if (has_value) line(r + ";");
            indent_--;
        });
        return "({\n" + body + std::string(static_cast<std::size_t>(indent_) * 4, ' ') + "})";
    }

    void assign(Stmt* s) {
        Expr* target = s->target;
        if (target->kind == ExprKind::name && target->ref != Ref::local) {
            discard(s->value, s->drop_value);  // `_ = e`
            return;
        }
        Type* t = target->type;
        // In nodes[i].next = add(mut nodes), add can give the list other memory. Keep the
        // indexes (and the old number for op=), then find the destination after the value.
        if (through_memory(target) && place_root_local(target) && disturbs(s->value, target)) {
            std::string decls;
            std::vector<const Expr*> keys;
            hold_indexes(target, s->value, decls, keys, s->compound);
            std::string at = mut_place(target);
            for (const Expr* k : keys) held_indexes_.erase(k);
            std::string c = ctype(t), v = tmp();
            if (s->compound) {
                std::string old = tmp();
                Type* rhs = s->value->type;
                line(InOrder() << "{ " << decls << c << " " << old << " = " << at << "; " << ctype(rhs) << " " << v << " = " <<
                     value(s->value, rhs) << "; " << at << " = " << operate(s->op, t, rhs, old, v, s->value, s->span) << "; }");
            } else if (s->drop_old) {
                std::string p = tmp();
                line(InOrder() << "{ " << decls << c << " " << v << " = " << value(s->value, t) << "; " << c << "* " << p <<
                     " = &" << at << "; " << drop_fn(t) << "(" << p << "); *" << p << " = " << v << "; }");
            } else {
                line(InOrder() << "{ " << decls << c << " " << v << " = " << value(s->value, t) << "; " << at << " = " << v << "; }");
            }
            return;
        }
        if (s->drop_old) {
            if (is_panic_trace(target)) {
                if (uses_) uses_->add_type(target->lhs->type);
                std::string bc = ctype(target->lhs->type), b = tmp(), v = tmp();
                line(InOrder() << "{ " << bc << "* " << b << " = &" << mut_place(target->lhs) << "; cx_String " << v << " = " <<
                     value(s->value, t) << "; cx_drop_String(&" << b << "->trace); cx_panic_trace_release(" << b <<
                     "->raw_trace); " << b << "->raw_trace = 0; " << b << "->trace = " << v << "; }");
                return;
            }
            const Local* root = place_root_local(target);
            if (root && !effects(s->value) &&
                drop_old_value_independent(s->value, local_name(root))) {
                if (place_has_effects(target)) {
                    std::string p = tmp();
                    line(InOrder() << "{ " << ctype(t) << "* " << p << " = &" << mut_place(target) << "; " << drop_fn(t) << "(" << p <<
                         "); *" << p << " = " << value(s->value, t) << "; }");
                } else {
                    std::string p = mut_place(target);
                    line(drop_fn(t) + "(&" + p + "); " + p + " = " + value(s->value, t) + ";");
                }
                return;
            }
            // The new value is worked out before the old one is dropped, since it can read it.
            std::string c = ctype(t), v = tmp();
            if (place_has_effects(target)) {
                std::string p = tmp();
                line(InOrder() << "{ " << c << "* " << p << " = &" << mut_place(target) << "; " << c << " " << v << " = " << value(s->value, t) << "; " <<
                     drop_fn(t) << "(" << p << "); *" << p << " = " << v << "; }");
            } else {
                std::string p = mut_place(target);
                line("{ " + c + " " + v + " = " + value(s->value, t) + "; " + drop_fn(t) + "(&" + p + "); " + p + " = " + v +
                     "; }");
            }
            return;
        }
        if (!s->compound) {
            // Java evaluates the place's parts, then the value, then stores.
            bool finds = place_has_effects(target);
            if (finds && (effects(s->value) || in_turn({{target, t, Pass::mut_address}, {s->value, t}}, 0)[0])) {
                std::string p = tmp(), v = tmp();
                line(InOrder() << "{ " << ctype(t) << "* " << p << " = " << place_address(target) << "; " << ctype(t) << " " << v << " = " <<
                     value(s->value, t) << "; *" << p << " = " << v << "; }");
            } else if (!finds && through_memory(target) && effects(s->value)) {
                // A box's value: the new value can give the box other memory.
                std::string v = tmp();
                line(InOrder() << "{ " << ctype(t) << " " << v << " = " << value(s->value, t) << "; " << place(target) << " = " << v << "; }");
            } else {
                line(InOrder() << place(target) << " = " << value(s->value, t) << ";");
            }
            return;
        }
        // `a op= b`: the place's parts, then its old value, then `b`.
        if (effects(s->value) || place_has_effects(target)) {
            std::string p = tmp(), old = tmp(), v = tmp();
            line(InOrder() << "{ " << ctype(t) << "* " << p << " = " << place_address(target) << "; " << ctype(t) << " " << old << " = *" << p << "; " <<
                 ctype(s->value->type) << " " << v << " = " << value(s->value, s->value->type) << "; *" << p << " = " <<
                 operate(s->op, t, s->value->type, old, v, s->value, s->span) << "; }");
        } else {
            std::string p = place(target);
            line(p + " = " + operate(s->op, t, s->value->type, p, expr(s->value), s->value, s->span) + ";");
        }
    }

    // --- evaluation order ------------------------------------------------------------------------

    // Whether evaluating `e` can have an effect or panic, so that Java's left-to-right order
    // decides what happens (C leaves the order of operands unspecified).
    static bool effects(const Expr* e) {
        if (!e) return false;
        if (e->has_bits) return false;
        switch (e->kind) {
            case ExprKind::int_lit: case ExprKind::float_lit: case ExprKind::char_lit: case ExprKind::bool_lit:
            case ExprKind::name: case ExprKind::self:
                return false;
            case ExprKind::string_lit:
                for (const Expr* x : e->parts->interpolations) if (effects(x)) return true;
                return false;
            case ExprKind::unary: return effects(e->lhs);
            case ExprKind::binary:
                if ((e->op == Op::div || e->op == Op::rem) && is_int(e->type) && !e->rhs->has_bits) return true;
                return effects(e->lhs) || effects(e->rhs);
            case ExprKind::none_lit: return false;
            case ExprKind::field:
                if (e->ref == Ref::variant) return false;
                return effects(e->lhs);
            case ExprKind::optional_field: return effects(e->lhs);
            case ExprKind::index: case ExprKind::slice: return true;
            case ExprKind::tuple:
                for (const Expr* x : e->parts->elems) if (effects(x)) return true;
                return false;
            case ExprKind::call:
                if (e->call == CallKind::convert || e->call == CallKind::try_from) return effects(e->args[0].value);
                if (e->call == CallKind::some || e->call == CallKind::variant || e->call == CallKind::construct) {
                    for (const Arg& a : e->args) if (effects(a.value)) return true;
                    return false;
                }
                if (e->call == CallKind::prim_method) {
                    if (e->prim == PrimMethod::floor_div || e->prim == PrimMethod::floor_mod) return true;
                    for (const Arg& a : e->args) if (effects(a.value)) return true;
                    return effects(e->callee->lhs);
                }
                if (e->call == CallKind::builtin_method) {
                    BMethod b = e->bmethod;
                    if (b == BMethod::len || b == BMethod::is_empty || b == BMethod::capacity) return effects(e->callee->lhs);
                }
                return true;
            case ExprKind::struct_lit:
                for (const FieldInit& f : e->parts->fields) if (effects(f.value)) return true;
                return false;
            case ExprKind::array_lit:
                for (const Expr* x : e->parts->elems) if (effects(x)) return true;
                return false;
            default: return true;
        }
    }

    // Whether working out `e` changes nothing and takes nothing, though it can panic, as `xs[i]` can.
    static bool only_reads(const Expr* e) {
        if (!e || !effects(e)) return true;
        switch (e->kind) {
            case ExprKind::field: return only_reads(e->lhs);
            case ExprKind::unary: return is_numeric(e->type) && only_reads(e->lhs);
            case ExprKind::binary:
                return (is_numeric(e->type) || e->type->kind == TypeKind::bool_) && is_numeric(e->lhs->type) && is_numeric(e->rhs->type) &&
                       only_reads(e->lhs) && only_reads(e->rhs);
            case ExprKind::index: return plain_elements(e->lhs->type) && !e->box_value && only_reads(e->lhs) && only_reads(e->rhs);
            case ExprKind::call: return e->call == CallKind::convert && only_reads(e->args[0].value);
            default: return false;
        }
    }

    // A list or an array whose elements are its own.
    static bool plain_elements(const Type* t) {
        return t->kind == TypeKind::array ||
               (t->kind == TypeKind::list && !t->heap && !t->shared && !t->boxed && !t->arena_list);
    }

    bool drop_old_value_independent(const Expr* e, const std::string& target_root) const {
        if (!e) return false;
        auto values_independent = [&](const auto& values) {
            for (const Expr* value : values) {
                if (!drop_old_value_independent(value, target_root)) return false;
            }
            return true;
        };
        switch (e->kind) {
            case ExprKind::int_lit:
            case ExprKind::float_lit:
            case ExprKind::bool_lit:
            case ExprKind::char_lit:
            case ExprKind::none_lit:
                return true;
            case ExprKind::string_lit:
                return e->parts->interpolations.empty();
            case ExprKind::name:
                if (e->ref == Ref::variant) return true;
                return e->ref == Ref::local && e->local && local_name(e->local) != target_root;
            case ExprKind::self:
                return e->local && local_name(e->local) != target_root;
            case ExprKind::field:
                return e->ref == Ref::variant;
            case ExprKind::tuple:
                return values_independent(e->parts->elems);
            case ExprKind::call:
                if (e->call == CallKind::construct) return e->type && e->type->kind == TypeKind::struct_ && e->args.empty();
                if (e->call != CallKind::some && e->call != CallKind::variant) return false;
                for (const Arg& arg : e->args) {
                    if (!drop_old_value_independent(arg.value, target_root)) return false;
                }
                return true;
            case ExprKind::struct_lit:
                for (const FieldInit& field : e->parts->fields) {
                    if (!field.value || !drop_old_value_independent(field.value, target_root)) return false;
                }
                return true;
            default:
                return false;
        }
    }

    static bool is_constant(const Expr* e) {
        return e->has_bits || (e->kind == ExprKind::string_lit && e->parts->interpolations.empty()) || e->kind == ExprKind::float_lit;
    }

    static bool is_place(const Expr* e) {
        while (e->kind == ExprKind::field || e->kind == ExprKind::index || e->kind == ExprKind::unwrap) e = e->lhs;
        return (e->kind == ExprKind::name || e->kind == ExprKind::self) && e->ref == Ref::local;
    }

    // Whether it's a field, an element or an unwrapped value of a new value kept in a temporary for
    // the statement, as `find()!.names[0]` is.
    static bool in_temp(const Expr* e) {
        while ((e->kind == ExprKind::field || e->kind == ExprKind::index || e->kind == ExprKind::unwrap) && !e->temp) e = e->lhs;
        return e->temp;
    }

    // Whether the C of `place(e)` is something C can take the address of.
    bool has_address(Expr* e) {
        if (is_place(e) || in_temp(e) || e->ref == Ref::const_) return true;
        switch (e->kind) {
            case ExprKind::field: return !is_panic_trace(e) && has_address(e->lhs);
            // An element of anything but an array is behind a pointer.
            case ExprKind::index:
                return (e->lhs->type->kind != TypeKind::array && e->lhs->type->kind != TypeKind::simd) || has_address(e->lhs);
            case ExprKind::array_lit: return e->parts->repeat ? e->parts->elems[0]->has_bits && e->parts->elems[0]->const_bits == 0 : !effects(e);
            case ExprKind::string_lit: return e->parts->interpolations.empty();
            default: return false;
        }
    }

    // `v`, the operand `e`, for a C statement that also reads the length or the like of a collection
    // `e` can change, which C may do first: it's worked out in `decls` then.
    std::string settled(Expr* e, const std::string& v, std::string& decls) {
        if (!effects(e)) return v;
        std::string t = tmp();
        decls += ctype(e->type) + " " + t + " = " + v + "; ";
        return t;
    }

    // An array constant named as it is, `TABLE` or `Type.TABLE`: a C constant that can be read in
    // place, where copying one of an embedded file's megabytes would overflow the stack.
    static bool const_array(const Expr* e) {
        return (e->kind == ExprKind::name || e->kind == ExprKind::field) && e->ref == Ref::const_ &&
               e->type->kind == TypeKind::array && !e->has_bits;
    }

    // Whether finding the place can panic or run code: a list's index is always checked when it
    // runs, an array's unless it's a constant.
    static bool place_has_effects(const Expr* e) {
        while (e->kind == ExprKind::field || e->kind == ExprKind::index || e->kind == ExprKind::unwrap) {
            if (e->kind == ExprKind::unwrap) return true;
            if (e->kind == ExprKind::index && !e->box_value &&
                (!e->rhs->has_bits || e->rhs->const_bits >= e->lhs->type->length ||
                 e->lhs->type->kind == TypeKind::list || e->lhs->type->kind == TypeKind::deque ||
                 e->lhs->type->kind == TypeKind::map || e->lhs->type->kind == TypeKind::slot_map)) {
                return true;
            }
            e = e->lhs;
        }
        return false;
    }

    // Whether the place is in memory another value holds, so finding it reads that value.
    static bool through_memory(const Expr* e) {
        for (; e->kind == ExprKind::field || e->kind == ExprKind::index || e->kind == ExprKind::unwrap; e = e->lhs) {
            if (e->kind == ExprKind::index && e->rhs->has_bits && e->lhs->type->kind == TypeKind::array) continue;
            if (e->kind != ExprKind::field) return true;
        }
        return false;
    }

    // `text`: a `str` or a `String` that's only looked at, as a `cx_str`, so a part of a `String`
    // isn't copied.
    enum class Pass { value, address, mut_address, text };

    struct Operand {
        Expr* e;
        Type* want;
        Pass pass = Pass::value;
        bool copied = false;  // `address` or `text`: of a copy, as an operand after it changes the place
    };

    // `s.to_bytes()` of text in a variable, or in a field of one, found with no effects.
    bool bytes_of_place(const Expr* e) const {
        if (e->kind != ExprKind::call || e->call != CallKind::builtin_method || e->bmethod != BMethod::to_bytes) return false;
        const Expr* s = e->callee->lhs;
        return is_place(s) && !s->temp && !s->str_view && place_root_local(s) && !place_has_effects(s);
    }

    // Whether the function, one around it or a closure in it makes a pointer that something can be
    // changed through. Which list one points into isn't followed: it may have been made from a view
    // of the list, or before the list moved to where it is.
    bool makes_pointers() {
        if (!makes_pointers_) {
            const Item* f = fn_;
            while (f && f->closure_in) f = f->closure_in;
            makes_pointers_ = !f || (f->body && makes_pointer(f->body));
        }
        return *makes_pointers_;
    }

    static bool makes_pointer(Block* b) {
        bool found = false;
        each_child(b, [&](Expr* x) { found = found || makes_pointer(x); }, [&](Block* c) { found = found || makes_pointer(c); });
        return found;
    }

    static bool makes_pointer(Expr* e) {
        if (e->kind == ExprKind::call) {
            if (e->call == CallKind::builtin_method && (e->bmethod == BMethod::as_mut_ptr || e->bmethod == BMethod::addr_to_ptr)) return true;
            if (e->call == CallKind::builtin && e->builtin == Builtin::addr_of && !e->args.empty() && e->args[0].is_mut) return true;
        }
        if (e->kind == ExprKind::closure && e->item && e->item->body && makes_pointer(e->item->body)) return true;
        bool found = false;
        each_child(e, [&](Expr* x) { found = found || makes_pointer(x); }, [&](Block* c) { found = found || makes_pointer(c); });
        return found;
    }

    // `xs[a..b]` of a constant array, or of a list or an array in a variable, or in a field or an
    // element of one, whose elements are `Copy`, with ends that change nothing.
    bool slice_of_place(const Expr* e) const {
        if (e->kind != ExprKind::slice || e->type->kind != TypeKind::list || !is_copy(e->type->elem)) return false;
        if (!only_reads(e->rhs->lhs) || !only_reads(e->rhs->rhs)) return false;
        const Expr* xs = e->lhs;
        if (const_array(xs)) return true;
        if (xs->temp || xs->str_view || !plain_elements(xs->type)) return false;
        const Expr* at = xs;
        for (; at->kind == ExprKind::field || at->kind == ExprKind::index; at = at->lhs) {
            if (at->kind == ExprKind::index && (at->box_value || !plain_elements(at->lhs->type) || !only_reads(at->rhs))) return false;
        }
        return is_place(at) && place_root_local(xs);
    }

    // Whether operand `i` is `s.to_bytes()` or `xs[a..b]` for a list that's only looked at, as in
    // `sha256(s.to_bytes())` and `sum(xs[2..8])`, and the text or the list stays as it is until the
    // call is over: then what's passed is a view of the bytes or the elements where they are, not a
    // copy. No other operand may change the text or the list, take it, or run code that could. A part
    // of a list is a copy in a function that makes pointers, as one may point into the list.
    bool views_part(const std::vector<Operand>& ops, std::size_t i) {
        const Operand& o = ops[i];
        if (o.pass != Pass::address || o.e->parts->to_dyn || o.want != o.e->type) return false;
        bool slice = slice_of_place(o.e);
        if (!slice && !bytes_of_place(o.e)) return false;
        const Local* whole = place_root_local(slice ? o.e->lhs : o.e->callee->lhs);  // null for a constant
        if (slice && whole && makes_pointers()) return false;
        for (std::size_t j = 0; j < ops.size(); j++) {
            const Operand& p = ops[j];
            if (j == i || (p.pass == Pass::address && (bytes_of_place(p.e) || slice_of_place(p.e)))) continue;
            if (!only_reads(p.e) || p.e->parts->to_dyn || (p.want && (p.want->kind == TypeKind::closure || p.want->kind == TypeKind::fn_))) return false;
            if (p.pass == Pass::address || p.pass == Pass::text || p.e->has_bits || (p.pass == Pass::value && is_copy(p.want))) continue;
            const Local* root = is_place(p.e) ? place_root_local(p.e) : nullptr;
            if (!root || root == whole) return false;
        }
        return true;
    }

    // --- what an operand reads, changes and takes (CLX-572) ----------------------------------------

    // What working out an expression does with a place: reads it, changes it, moves its value out and
    // leaves it empty, or moves it out and leaves it as it was, where nothing uses it again. `make` is
    // no place's: a value that owns memory is made.
    enum class Touch { read, change, clear, take, make };

    // Whether `e`, which `effects` says nothing about, makes a value that owns memory.
    static bool makes(const Expr* e) {
        if (e->parts->to_dyn || e->own_view) return true;
        switch (e->kind) {
            case ExprKind::string_lit: return !e->parts->interpolations.empty();
            case ExprKind::array_lit: return e->type->kind != TypeKind::array && !e->parts->elems.empty();
            case ExprKind::call:
                // `String("text")` is a view of the literal.
                if (e->call == CallKind::convert) return e->type->kind == TypeKind::string && !is_constant(e->args[0].value);
                return e->call == CallKind::construct && (!e->args.empty() || e->type->kind == TypeKind::receiver || e->type->kind == TypeKind::arena);
            default: return false;
        }
    }

    // Calls `f(root, place, touch)` for each place of a local that working out `e` touches. A place
    // is null when it's the whole local, which a closure captures. With `address`, `e` is a place
    // whose address is taken, so only the indexes in it are read.
    template <class F>
    static void touches(Expr* e, const F& f, bool address = false) {
        if (!address && makes(e)) f(static_cast<const Local*>(nullptr), static_cast<const Expr*>(nullptr), Touch::make);
        if (e->has_bits) return;
        if (is_place(e)) {
            const Expr* root = e;
            while (root->kind != ExprKind::name && root->kind != ExprKind::self) root = root->lhs;
            if (!address) f(root->local, e, Touch::read);
            for (Expr* x = e;; x = x->lhs) {
                if (x->changes && !address) f(root->local, x, Touch::change);
                if (x->moves) f(root->local, x, x->kind == ExprKind::field || root->local->clear_on_move ? Touch::clear : Touch::take);
                if (x == root) return;
                if (x->kind == ExprKind::index) touches(x->rhs, f);
            }
        }
        auto expr = [&](Expr* x) { touches(x, f); };
        auto block = [&](Block* b) { touches(b, f); };
        if (e->kind == ExprKind::closure && e->item) {
            for (const Local* l : e->item->captures) f(l, nullptr, Touch::read);
            for (const Local* l : e->item->changes) f(l, nullptr, Touch::change);
        } else if (e->kind == ExprKind::call) {
            // A method's callee is a field of its receiver.
            if (e->callee) expr(e->call != CallKind::value && e->callee->kind == ExprKind::field ? e->callee->lhs : e->callee);
            for (const Arg& a : e->args) expr(a.value);
        } else {
            each_child(e, expr, block);
        }
    }

    template <class F>
    static void touches(Block* b, const F& f) {
        for (Stmt* s : b->stmts) if (s->iter_next) touches(s->iter_next, f);
        each_child(b, [&](Expr* x) { touches(x, f); }, [&](Block* x) { touches(x, f); });
    }

    // Whether two places of one local are the same, or one is part of the other, as far as the fields
    // on the way to them tell. An element is all of its list.
    static bool overlap(const Expr* a, const Expr* b) {
        auto fields = [](const Expr* e) {
            std::vector<std::uint32_t> v;
            for (; e && e->kind != ExprKind::name && e->kind != ExprKind::self; e = e->lhs) {
                if (e->kind == ExprKind::field) v.push_back(e->field_index);
                else v.clear();
            }
            return v;
        };
        std::vector<std::uint32_t> x = fields(a), y = fields(b);
        return std::equal(x.rbegin(), x.rbegin() + static_cast<std::ptrdiff_t>(std::min(x.size(), y.size())), y.rbegin());
    }

    // Whether operand `o` is a place that's passed where it is.
    static bool in_place(const Operand& o) {
        return (o.pass == Pass::address || o.pass == Pass::mut_address) && is_place(o.e) && !o.e->temp && !o.e->str_view;
    }

    template <class F>
    static void touches(const Operand& o, const F& f) {
        // A closure takes the addresses of what it captures, which only a call of it reads.
        if (o.e->kind != ExprKind::closure) touches(o.e, f, in_place(o) && !o.copied);
    }

    // Whether working out `e` changes or clears what's at `at`, or a part of it, or moves away the
    // memory it's in, which what it's given to can free.
    static bool disturbs(Expr* e, const Expr* at) {
        const Local* root = place_root_local(at);
        if (root->addressed && effects(e)) return true;
        bool in_memory = at->type->kind == TypeKind::string || through_memory(at), v = false;
        touches(e, [&](const Local* l, const Expr* x, Touch t) {
            v = v || (l == root && (t == Touch::change || t == Touch::clear || (t == Touch::take && in_memory)) && overlap(at, x));
        });
        return v;
    }

    // Whether operand `i` is passed as a copy, the value it has when its turn comes, as one after it
    // changes or clears it: a `Copy` value that would be passed where it is, or one that's only looked
    // at, as a side of `==` is, of whose memory a view would be taken before that.
    static bool changed_later(const std::vector<Operand>& ops, std::size_t i) {
        const Expr* at = ops[i].e;
        if (ops[i].pass == Pass::text) {
            at = text_of(at);
            if (at->type->kind != TypeKind::string || !is_place(at) || at->temp) return false;
        } else if (ops[i].pass == Pass::value) {
            if (is_copy(at->type) || at->temp || owned(at)) return false;
        } else if (ops[i].pass != Pass::address || !is_copy(at->type) || !in_place(ops[i])) {
            return false;
        }
        for (std::size_t j = i + 1; j < ops.size(); j++) {
            if (ops[j].e->kind != ExprKind::closure && disturbs(ops[j].e, at)) return true;
        }
        return false;
    }

    // The text that `e` is a part of, as `s` for `s[a..b].trim()`, or `e` itself.
    static const Expr* text_of(const Expr* e) {
        while (is_part(e)) e = e->kind == ExprKind::slice ? e->lhs : e->callee->lhs;
        return e;
    }

    // Whether a copy of a `t` can be made: not of what stands for something of the system's, or holds
    // it, as `.copy()` has it.
    static bool can_copy(const Type* type) {
        std::vector<const Type*> types{type};
        for (std::size_t i = 0; i < types.size(); i++) {
            const Type* t = types[i];
            if (t->kind == TypeKind::receiver || t->kind == TypeKind::thread || t->kind == TypeKind::library) return false;
            if (t->kind == TypeKind::struct_ && t->item->is_handle) return false;
            if (t->shared) continue;
            for (const Type* x : held(t)) {
                if (std::find(types.begin(), types.end(), x) == types.end()) types.push_back(x);
            }
        }
        return true;
    }

    // A copy of what operand `o` looks at, which is kept until the statement ends.
    std::string kept_copy(const Operand& o, std::string& decls) {
        bool text = o.pass == Pass::text;
        const Type* type = text ? text_of(o.e)->type : o.e->type;
        std::string t = tmp(), v = text ? "cx_string_from(" + text_view(o.e) + ")" : copy_fn(type) + "(&" + place(o.e) + ")";
        frames_.back().temps.push_back({t, type});
        decls += t + " = " + v + "; ";
        return text ? "cx_sv(" + t + ")" : t;
    }

    void hold_indexes(Expr* e, Expr* x, std::string& decls, std::vector<const Expr*>& keys, bool twice = false) {
        Operand op{x, x->type};
        hold_indexes(e, std::span<const Operand>(&op, 1), decls, keys, twice);
    }

    // Before the place `e` is found, when more operands follow its indexes and precede its use:
    // the indexes go into variables `decls` declares, which stand for them until `keys` are taken out
    // of `held_indexes_`, unless none of them has an effect or depends on a later operand.
    // Even an argument that leaves the collection alone can replace a key.
    // With `twice` the place is found twice, so an index that makes a value, as a text key does, is kept too.
    void hold_indexes(Expr* e, std::span<const Operand> later, std::string& decls, std::vector<const Expr*>& keys,
                      bool twice = false) {
        bool needed = false;
        std::vector<Expr*> found;
        for (; e->kind != ExprKind::name && e->kind != ExprKind::self; e = e->lhs) {
            if (e->kind != ExprKind::index || e->box_value || e->rhs->has_bits || is_constant(e->rhs) || held_indexes_.count(e->rhs))
                continue;
            found.push_back(e);
            needed = needed || effects(e->rhs) || (twice && !is_place(e->rhs));
            touches(e->rhs, [&](const Local* l, const Expr* y, Touch) {
                if (!needed && l && y) {
                    needed = std::any_of(later.begin(), later.end(), [&](const Operand& x) { return disturbs(x.e, y); });
                }
            });
        }
        for (std::size_t i = needed ? found.size() : 0; i-- > 0;) {
            const Type* at = found[i]->lhs->type;
            Expr* k = found[i]->rhs;
            bool text = is_table(at) && str_key(at);
            std::vector<Operand> ops{{k, k->type, text ? Pass::text : Pass::value}};
            ops.insert(ops.end(), later.begin(), later.end());
            for (std::size_t j = 0; j < i; j++) ops.push_back({found[j]->rhs, found[j]->rhs->type});
            std::string t;
            if (changed_later(ops, 0) && can_copy(k->type)) {
                t = kept_copy(ops[0], decls);
            } else {
                t = tmp();
                std::string v = text ? text_view(k) : value(k, k->type);
                decls += (text ? "cx_str" : ctype(k->type)) + " " + t + " = " + v + "; ";
            }
            held_indexes_[k] = t;
            keys.push_back(k);
        }
    }

    // When an argument of the built-in method `e` can give a collection its receiver is in other memory: the
    // receiver's indexes are worked out first, in `open`, which starts the method's C, and `p` is the
    // receiver's address, found where it's used, after the arguments.
    bool late_receiver(Expr* e, std::string& p, std::string& open) {
        std::vector<Operand> later;
        for (const Arg& a : e->args) {
            // A closure runs while the receiver is in use.
            if (a.value->kind != ExprKind::closure) later.push_back({a.value, a.value->type});
        }
        return late_receiver(e->callee->lhs, later, p, open);
    }

    bool late_receiver(Expr* recv, const std::vector<Operand>& later, std::string& p, std::string& open) {
        if (!is_place(recv) || !through_memory(recv) || !place_root_local(recv)) return false;
        if (std::none_of(later.begin(), later.end(), [&](const Operand& o) { return disturbs(o.e, recv); })) return false;
        std::string decls;
        std::vector<const Expr*> keys;
        // `p` is written more than once, so a key that has to be made is made here.
        hold_indexes(recv, later, decls, keys, true);
        p = "(" + address(recv) + ")";
        for (const Expr* k : keys) held_indexes_.erase(k);
        open = "({ " + decls;
        return true;
    }

    // The operands from `last` on, the last one with an effect, that must be worked out before the
    // ones after them, which only read, or move a value out. C leaves the order open, and clang
    // takes a call's arguments from the right when it compiles for MSVC.
    static std::vector<char> in_turn(const std::vector<Operand>& ops, int last) {
        std::vector<char> v(ops.size());
        std::size_t from = last < 0 ? 0 : static_cast<std::size_t>(last);
        for (std::size_t j = from + 1; j < ops.size(); j++) {
            touches(ops[j], [&](const Local* l, const Expr* x, Touch t) {
                bool clears = t == Touch::clear;
                // What was moved out or made is lost when an operand before it leaves the statement.
                if (last >= 0 && !v[from] && (clears || t == Touch::make) && may_exit(ops[from].e)) v[from] = 1;
                if (!l || (!clears && last < 0)) return;
                for (std::size_t i = from; i < (clears ? j : from + 1); i++) {
                    if (l->addressed && last >= 0 && i == from) v[i] = 1;
                    if (v[i]) continue;
                    touches(ops[i], [&](const Local* m, const Expr* y, Touch u) {
                        if (m == l && (clears || u == Touch::change) && overlap(x, y)) v[i] = 1;
                    });
                }
            });
        }
        return v;
    }

    // Whether an operand's value is its own, to be dropped if nothing takes it: it isn't a place that's
    // only looked at, or a value the statement keeps. A `dyn` made of one is, in memory of its own.
    static bool owned(const Expr* e) {
        if (e->parts->to_dyn) return true;
        if (e->temp) return false;
        if (!is_place(e)) return true;
        while (e->kind == ExprKind::unwrap && !e->moves) e = e->lhs;
        return e->moves;
    }

    // Emits operands in Java's order: when a later operand has an effect, every earlier one that
    // isn't a constant is evaluated into a temporary first, and so is one that a later one with no
    // effect of its own depends on. Returns the C for each, and the declarations that must come
    // first in `decls`. With `held`, no effect is left in the C for them.
    std::vector<std::string> sequence(std::vector<Operand> ops, std::string& decls, bool held = false) {
        int last = -1;
        for (int i = 0; i < static_cast<int>(ops.size()); i++) {
            Operand& o = ops[i];
            bool is_addr = o.pass == Pass::address || o.pass == Pass::mut_address;
            bool temp_view =
                is_addr && (!is_place(o.e) || o.e->str_view) && !o.e->temp && !const_array(o.e);
            if (effects(o.e) || temp_view) last = i;
            o.copied = changed_later(ops, static_cast<std::size_t>(i));
        }
        std::vector<char> turn = in_turn(ops, last);
        std::vector<std::string> out;
        // An owned operand waits in a statement temporary when a later one can leave early (see
        // below). Then the last operand with an effect is worked out in order too, so the C
        // arguments have no effects left but the moves out of those temporaries, and C's
        // unspecified argument order can't run a move before the operand that leaves.
        for (int i = 0; i < static_cast<int>(ops.size()); i++) {
            const Operand& o = ops[i];
            bool in_order = i < last || (i == last && held) || turn[static_cast<std::size_t>(i)];
            bool is_addr = o.pass == Pass::address || o.pass == Pass::mut_address;
            // A borrowed element has no stable address across a later argument that
            // can move the collection. Save its keys now, then take the address after
            // the remaining arguments have run. Copy arguments keep their earlier value.
            if (is_addr && in_place(o) && through_memory(o.e) && !o.copied && !o.e->parts->to_dyn) {
                auto j = std::find_if(ops.begin() + i + 1, ops.end(), [&](const Operand& later) {
                    return later.e->kind != ExprKind::closure && disturbs(later.e, o.e);
                });
                if (j != ops.end()) {
                    std::vector<const Expr*> keys;
                    hold_indexes(o.e, std::span<const Operand>(ops).subspan(static_cast<std::size_t>(i + 1)), decls, keys);
                    out.push_back(o.pass == Pass::mut_address ? mut_address(o.e) : place_address(o.e));
                    for (const Expr* k : keys) held_indexes_.erase(k);
                    held = true;
                    continue;
                }
            }
            if (is_addr && o.e->parts->to_dyn) {
                out.push_back(dyn_view(o.e, in_order, o.copied, decls));
                continue;
            }
            if (views_part(ops, static_cast<std::size_t>(i))) {
                if (o.e->kind == ExprKind::slice) {
                    SliceRange r = slice_range(o.e);
                    std::string t = tmp();
                    // An empty one has no memory, as a copy hasn't.
                    decls += r.decls + "const " + ctype(o.want) + " " + t + " = { .ptr = (" + ctype(o.want->elem) + "*)(" + r.end +
                             " == " + r.lo + " ? 0 : " + r.src + "), .len = " + r.end + " - " + r.lo + ", .cap = " + r.end + " - " +
                             r.lo + " }; ";
                    out.push_back("&" + t);
                    continue;
                }
                std::string s = tmp(), t = tmp();
                decls += "cx_str " + s + " = " + text_view(o.e->callee->lhs) + "; const " + ctype(o.want) + " " + t + " = { .ptr = (cx_u8*)(" +
                         s + ".len ? " + s + ".ptr : 0), .len = " + s + ".len }; ";
                out.push_back("&" + t);
                continue;
            }
            if (is_addr) {
                bool is_mut = o.pass == Pass::mut_address;
                // A view passed on as it is: the pointer, whatever its type's layout (CLX-816). In a
                // loop it does need it, for the hint that lets clang read the view once before the
                // loop when the function it's passed to is inlined.
                if (loop_depth_ == 0 && (o.e->kind == ExprKind::name || o.e->kind == ExprKind::self) && o.e->ref == Ref::local &&
                    !o.e->temp && !o.e->str_view && !o.copied && is_pointer(o.e->local)) {
                    out.push_back("&(*" + local_name(o.e->local) + ")");
                    continue;
                }
                // A `str` for a `String` is a new `String` viewing its bytes, kept in a temporary.
                if ((is_place(o.e) || o.e->temp) && !o.e->str_view && !o.copied) {
                    // A temporary is a place that lasts until the statement ends.
                    std::string a = is_mut ? mut_address(o.e) : place_address(o.e);
                    if (in_order && (o.e->temp || place_has_effects(o.e))) {
                        std::string t = tmp();
                        decls += (is_mut ? "" : "const ") + ctype(o.want) + "* " + t + " = " + a + "; ";
                        a = t;
                    }
                    out.push_back(a);
                } else if (const_array(o.e) && o.e->type == o.want) {
                    // Read where it is, as nothing can change it.
                    out.push_back("&" + const_value(o.e));
                } else {
                    std::string t = tmp();
                    decls += ctype(o.want) + " " + t + " = " + value(o.e, o.want) + "; ";
                    out.push_back("&" + t);
                }
                continue;
            }
            bool text = o.pass == Pass::text;
            if (o.copied) {
                // The memory it would view can be gone when it's read. One that can't be copied is
                // read after them all, as a function reads what it's passed a view of.
                bool copy = text || can_copy(o.e->type);
                held = held || !copy;
                out.push_back(copy ? kept_copy(o, decls) : place(o.e));
                continue;
            }
            std::string v = text ? text_view(o.e) : value(o.e, o.want);
            if (in_order && !is_constant(o.e)) {
                std::string t = tmp();
                if (text) {
                    decls += "cx_str " + t + " = " + v + "; ";
                    v = t;
                } else if (i < last && !is_copy(o.want) && owned(o.e) && exits_after(ops, i)) {
                    // A later operand can leave the statement, and this value must be dropped
                    // then: it waits in one of the statement's temporaries, zeroed as it moves on.
                    held = true;
                    frames_.back().temps.push_back({t, o.want});
                    decls += t + " = " + v + "; ";
                    v = "({ " + ctype(o.want) + " " + t + "_v = " + t + "; " + t + " = " + zero(o.want) + "; " + t + "_v; })";
                } else {
                    decls += ctype(o.want) + " " + t + " = " + v + "; ";
                    v = t;
                }
            }
            out.push_back(v);
        }
        return out;
    }

    static bool exits_after(const std::vector<Operand>& ops, int i) {
        for (std::size_t j = static_cast<std::size_t>(i) + 1; j < ops.size(); j++) {
            if (may_exit(ops[j].e)) return true;
        }
        return false;
    }

    // Whether working out `e` can leave the statement early: a `try`, or a `return`, `fail`,
    // `break` or `continue` inside it.
    static bool may_exit(Expr* e) {
        if (e->kind == ExprKind::try_) return true;
        bool v = false;
        each_child(e, [&](Expr* x) { v = v || may_exit(x); }, [&](Block* b) { v = v || may_exit(b); });
        return v;
    }

    static bool may_exit(Block* b) {
        for (const Stmt* s : b->stmts) {
            if (s->kind == StmtKind::return_ || s->kind == StmtKind::fail || s->kind == StmtKind::break_ ||
                s->kind == StmtKind::continue_) {
                return true;
            }
        }
        bool v = false;
        each_child(b, [&](Expr* x) { v = v || may_exit(x); }, [&](Block* c) { v = v || may_exit(c); });
        return v;
    }

    // The value of `e`, which goes in a block of memory of its own that's allocated first, so it can
    // be written straight there. When working it out can leave the statement, as in `Box(try f())`,
    // it's worked out before that, into a variable `first` declares, or the block would be lost.
    std::string value_before_block(Expr* e, Type* t, std::string& first) {
        std::string v = value(e, t);
        if (!may_exit(e)) return v;
        std::string held = tmp();
        first = ctype(t) + " " + held + " = " + v + "; ";
        return held;
    }

    static std::string wrap(const std::string& decls, const std::string& e) {
        if (decls.empty()) return e;
        return "({ " + decls + e + "; })";
    }

    // --- expressions -------------------------------------------------------------------------------

    // `e` as a value of type `want`. A diverging expression still needs a value in C.
    std::string value(Expr* e, Type* want) {
        if (e->type->kind == TypeKind::never && want && want->kind != TypeKind::never && want->kind != TypeKind::unit) {
            return "({ " + expr(e) + "; __builtin_unreachable(); " + zero(want) + "; })";
        }
        if (e->str_view) return "cx_str_view(" + expr(e) + ")";  // CLX-141
        return expr(e);
    }

    static const char* zeros(const Type* t) {
        while (t->kind == TypeKind::optional) t = t->elem;
        return starts_empty(t) ? "{}" : "{0}";
    }

    std::string zero(const Type* t) {
        switch (t->kind) {
            case TypeKind::struct_: case TypeKind::array: case TypeKind::str: case TypeKind::optional:
            case TypeKind::tuple: case TypeKind::string: case TypeKind::list: case TypeKind::deque: case TypeKind::map:
            case TypeKind::set: case TypeKind::arena: case TypeKind::sender: case TypeKind::receiver: case TypeKind::thread:
            case TypeKind::library: case TypeKind::dyn: case TypeKind::slot_map: case TypeKind::handle:
            case TypeKind::simd:
                return "(" + ctype(t) + ")" + zeros(t);
            case TypeKind::enum_: return t->has_data ? "(" + ctype(t) + "){0}" : "(" + ctype(t) + ")0";
            default: return "(" + ctype(t) + ")0";
        }
    }

    // An integer as a number without a cast, for an initializer, which converts it to its type.
    static std::string plain_int(const Type* t, std::uint64_t bits) {
        if (t->is_signed) {
            auto v = static_cast<std::int64_t>(bits);
            if (v == INT64_MIN) return "(-9223372036854775807LL - 1)";
            return std::to_string(v) + (t->bits == 64 ? "LL" : "");
        }
        return std::to_string(bits) + (t->bits == 64 ? "ULL" : "u");
    }

    std::string int_const(const Type* t, std::uint64_t bits) {
        if (t->kind == TypeKind::bool_) return bits ? "1" : "0";
        if (t->kind == TypeKind::enum_) return int_const(t->repr, bits);
        std::string c = ctype(t);
        if (t->is_signed) {
            auto v = static_cast<std::int64_t>(bits);
            if (v == INT64_MIN) return "((" + c + ")(-9223372036854775807LL - 1))";
            if (v == INT32_MIN) return "((" + c + ")(-2147483647 - 1))";
            std::string digits = std::to_string(v);
            if (t->bits == 64) digits += "LL";
            return v < 0 ? "((" + c + ")" + digits + ")" : "((" + c + ")" + digits + ")";
        }
        std::string digits = std::to_string(bits);
        if (t->bits == 64) digits += "ULL";
        else digits += "u";
        return "((" + c + ")" + digits + ")";
    }

    std::string float_const(const Type* t, std::uint64_t bits) {
        double d;
        std::memcpy(&d, &bits, sizeof d);
        bool f32 = t->bits == 32;
        if (d != d) return f32 ? "__builtin_nanf(\"\")" : "__builtin_nan(\"\")";
        if (d == HUGE_VAL) return f32 ? "__builtin_inff()" : "__builtin_inf()";
        if (d == -HUGE_VAL) return f32 ? "(-__builtin_inff())" : "(-__builtin_inf())";
        char buf[64];
        std::snprintf(buf, sizeof buf, "%a", d);
        // Windows' C library writes `0x1.8000000000000p+0` for what others' write `0x1.8p+0`.
        std::string s = buf;
        if (std::size_t dot = s.find('.'); dot != std::string::npos) {
            std::size_t p = s.find('p'), keep = p;
            while (s[keep - 1] == '0') keep--;
            if (keep - 1 == dot) keep = dot;
            s.erase(keep, p - keep);
        }
        if (f32) s += "f";
        return "(" + s + ")";
    }

    std::string str_const(std::string_view s) {
        return "((cx_str){(const cx_u8*)" + c_string_literal(s) + ", " + std::to_string(s.size()) + "})";
    }

    // The text of a string literal without interpolations.
    static std::string literal_text(const Expr* e) {
        std::string s;
        for (const StringPart& p : e->literal->parts) {
            if (!p.is_expr) s += p.text;
        }
        return s;
    }

    // Analyze includes 64 bytes. The no_hidden_copies contract only covers larger values.
    void copies_whole(const Type* t, Lowered::Spot at) {
        if (!spots_) return;
        auto bytes = approx_bytes(t);
        if (bytes < 64) return;
        const char* key = bytes == 64 ? "(copy64)" : "(copy)";
        at.copied = t;
        (*spots_)[key].push_back(at);
        log_.push_back(key);
        notes_++;
    }

    // Whether `v` is a temporary such as `cx_t3` or a part of one. It has what was just worked out, and
    // what copied a place there has been noted.
    static bool in_temporary(const std::string& v) {
        if (v.compare(0, 4, "cx_t") != 0) return false;
        std::size_t i = 4;
        while (i < v.size() && v[i] >= '0' && v[i] <= '9') i++;
        return i > 4 && (i == v.size() || v[i] == '.');
    }

    // The type of the elements that a call of a built-in method copies out of what keeps them.
    static const Type* copied_out(const Expr* e) {
        if (e->kind != ExprKind::call || e->call != CallKind::builtin_method) return nullptr;
        switch (e->bmethod) {
            case BMethod::get: case BMethod::first: case BMethod::last: case BMethod::floor: case BMethod::ceiling:
            case BMethod::lower: case BMethod::higher: case BMethod::peek: case BMethod::list_min: case BMethod::list_max:
            case BMethod::list_find: case BMethod::list_filter: case BMethod::ptr_read: case BMethod::ptr_read_at: {
                const Type* t = e->type;
                if (t->kind == TypeKind::optional || t->kind == TypeKind::list) t = t->elem;
                return is_copy(t) ? t : nullptr;
            }
            case BMethod::extend: {
                const Type* t = e->callee && e->callee->lhs ? e->callee->lhs->type->elem : nullptr;
                return t && is_copy(t) ? t : nullptr;
            }
            default: return nullptr;
        }
    }

    // An expression, with what the ownership pass decided about it: a new value kept for the
    // statement, a move that zeroes what it leaves, or a field moved out of a new value.
    std::string expr(Expr* e) {
        if (!held_indexes_.empty()) {
            if (auto it = held_indexes_.find(e); it != held_indexes_.end()) return it->second;
        }
        if (spots_) {
            std::size_t since = notes_;
            // A place used as a value: all of it is copied, moved or not.
            if (is_place(e) && !e->has_bits) copies_whole(e->type, {e});
            if (const Type* t = copied_out(e)) copies_whole(t, {e});
            std::string c = e->parts->to_dyn ? dyn_box(e) : expr_plain(e);
            note(c, since, {e});
            return c;
        }
        if (e->parts->to_dyn) return dyn_box(e);
        return expr_plain(e);
    }

    std::string expr_plain(Expr* e) {
        if (e->temp && !frames_.empty()) return temp_of(e);
        return expr_value(e);
    }

    // --- `dyn` (CLX-72) -------------------------------------------------------------------------

    // The table for the value `e`, which becomes a `dyn`, noted for its function's file.
    const DynTable& dyn_table(Expr* e) {
        auto key = std::make_pair(static_cast<const Type*>(e->parts->to_dyn), static_cast<const Type*>(e->type));
        std::unique_lock<std::mutex> lock(dyn_mu_, std::defer_lock);
        if (parallel_) lock.lock();
        std::unique_ptr<DynTable>& d = dyn_tables_[key];
        if (!d) {
            d = std::make_unique<DynTable>();
            d->dyn = e->parts->to_dyn;
            d->t = e->type;
            d->fns.assign(e->parts->dyn_fns.begin(), e->parts->dyn_fns.end());
            std::string name = "cx_vtab_" + part(e->parts->to_dyn) + "__" + part(e->type);
            d->name = name;
            for (int i = 2; !dyn_names_.insert(d->name).second; i++) d->name = name + "_" + std::to_string(i);
        }
        const DynTable* ptr = d.get();
        if (parallel_) lock.unlock();
        (void)ctype(e->type);
        (void)ctype(e->parts->to_dyn);
        if (uses_) {
            uses_->add_dyn(ptr);
            for (Item* f : ptr->fns) uses_->add_fn(f);
        }
        return *ptr;
    }

    // `e` as a `dyn` that owns it: the value, moved to the heap, and its type's table.
    std::string dyn_box(Expr* e) {
        const DynTable& d = dyn_table(e);
        std::string c = ctype(e->type), v = tmp(), p = tmp();
        return "({ " + c + " " + v + " = " + expr_plain(e) + "; " + c + "* " + p + " = (" + c + "*)cx_alloc(sizeof(" + c + ")); *" +
               p + " = " + v + "; (" + ctype(e->parts->to_dyn) + "){ " + p + ", &" + d.name + " }; })";
    }

    // `e`, passed as a `dyn` that's only looked at: the address of a `dyn` of where it is, or of a
    // temporary it's kept in for the statement, so nothing is moved or allocated.
    std::string dyn_view(Expr* e, bool in_order, bool copied, std::string& decls) {
        const DynTable& d = dyn_table(e);
        std::string c = ctype(e->type), a;
        if ((is_place(e) || e->temp) && !copied) {
            a = place_address(e);
            if (in_order && (e->temp || place_has_effects(e))) {
                std::string t = tmp();
                decls += c + "* " + t + " = " + a + "; ";
                a = t;
            }
        } else {
            std::string t = tmp();
            decls += c + " " + t + " = " + expr_plain(e) + "; ";
            a = "&" + t;
        }
        return "&(" + ctype(e->parts->to_dyn) + "){ (void*)" + a + ", &" + d.name + " }";
    }

    // `d.m(...)` on a `dyn`: its table's function, given the value's address first.
    std::string dyn_call(Expr* e) {
        Type* dt = e->callee->lhs->type;
        std::uint32_t k = e->field_index;
        const Type* ft = dt->elems[k];
        bool mut_self = static_cast<ParamMode>(dt->modes[k]) == ParamMode::mut;
        auto op = [&](Expr* x, std::size_t p) -> Operand {
            if (p == 0) return {x, dt, mut_self ? Pass::mut_address : Pass::address};
            Type* t = ft->elems[p - 1];
            auto m = static_cast<ParamMode>(ft->modes[p - 1]);
            if (m == ParamMode::mut) return {x, t, Pass::mut_address};
            bool view = m == ParamMode::read && is_view_type(t);
            return {x, t, view ? Pass::address : Pass::value};
        };
        std::vector<Expr*> source{e->callee->lhs};
        for (const Arg& a : e->args) source.push_back(a.value);
        std::vector<Operand> ops;
        std::vector<std::size_t> param_of;
        for (Expr* x : source) {
            std::size_t p = 0;
            for (std::size_t i = 0; i < e->ordered_args.size(); i++) {
                if (e->ordered_args[i] == x) p = i;
            }
            ops.push_back(op(x, p));
            param_of.push_back(p);
        }
        for (std::size_t i = 0; i < e->ordered_args.size(); i++) {
            Expr* x = e->ordered_args[i];
            if (std::find(source.begin(), source.end(), x) != source.end()) continue;
            ops.push_back(op(x, i));
            param_of.push_back(i);
        }
        std::string decls;
        std::vector<std::string> v = sequence(ops, decls);
        std::vector<std::string> by_param(e->ordered_args.size());
        for (std::size_t i = 0; i < v.size(); i++) by_param[param_of[i]] = v[i];
        std::string r = tmp();
        decls += std::string(mut_self ? "" : "const ") + ctype(dt) + "* " + r + " = " + by_param[0] + "; ";
        std::string s = r + "->vt->m" + std::to_string(k) + "(" + r + "->data";
        for (std::size_t i = 1; i < by_param.size(); i++) s += ", " + by_param[i];
        return wrap(decls, s + ")");
    }

    // A table's C: its type's drop and copy, a function for each method, and the table.
    std::string dyn_table_text(const DynTable& d) {
        const Type* t = d.t;
        const Type* dt = d.dyn;
        std::string c = ctype(t), n = d.name;
        std::string s = "static void " + n + "_drop(void* p) {" + (is_copy(t) ? std::string() : " " + drop_fn(t) + "((" + c + "*)p);") +
                        " cx_free(p, sizeof(" + c + ")); }\n";
        s += "static void* " + n + "_copy(const void* p) { " + c + "* q = (" + c + "*)cx_alloc(sizeof(" + c + ")); *q = " +
             (is_copy(t) ? "*(const " + c + "*)p" : copy_fn(t) + "((const " + c + "*)p)") + "; return q; }\n";
        std::string fields = n + "_drop, " + n + "_copy";
        for (std::size_t k = 0; k < d.fns.size() && k < dt->elems.size(); k++) {
            const Item* f = d.fns[k];
            const Type* ft = dt->elems[k];
            bool mut_self = static_cast<ParamMode>(dt->modes[k]) == ParamMode::mut;
            std::string ps = std::string(mut_self ? "void*" : "const void*") + " cx_s";
            const Local* self = f->params[0].local;
            std::string args = self->is_view ? "(" + std::string(mut_self ? "" : "const ") + c + "*)cx_s" : "*(const " + c + "*)cx_s";
            for (std::size_t i = 0; i < ft->elems.size(); i++) {
                std::string a = "a" + std::to_string(i);
                ps += ", " + param_ctype(ft->elems[i], static_cast<ParamMode>(ft->modes[i])) + " " + a;
                args += ", " + a;
            }
            if (f->track_caller) args += ", " + c_string_literal("<dyn>") + " \"\\000\" " + c_string_literal("<dyn>");
            bool none = ft->elem->kind == TypeKind::unit || ft->elem->kind == TypeKind::never;
            std::string m = n + "_m" + std::to_string(k);
            s += "static " + ctype(ft->elem) + " " + m + "(" + ps + ") { " + (none ? "" : "return ") + std::string(f->c_name) + "(" +
                 args + "); }\n";
            fields += ", " + m;
        }
        return s + "static const struct " + ctype(dt) + "_vt " + n + " = { " + fields + " };\n";
    }

    std::string expr_value(Expr* e) {
        if (e->moves && e->own_view) {
            // A `var` String that may hold a view: the bytes get an owner where it moves (CLX-310).
            std::string p = local_name(e->local), v = tmp();
            std::string zeroed = e->local->clear_on_move ? p + " = " + zero(e->type) + "; " : "";
            return "({ cx_String " + v + " = " + p + "; " + zeroed + "cx_string_owned(" + v + "); })";
        }
        if (e->moves && e->kind == ExprKind::field) {
            // A moved-from field is left droppable when its local is dropped.
            std::string p = mut_place(e), v = tmp();
            return "({ " + ctype(e->type) + " " + v + " = " + p + "; " + empty_state(e->type, p, handle_inside(e)) + "; " + v +
                   "; })";
        }
        if (e->moves && e->local && e->local->clear_on_move) {
            std::string p = local_name(e->local), v = tmp();
            return "({ " + ctype(e->type) + " " + v + " = " + p + "; " + empty_state(e->type, p) + "; " + v + "; })";
        }
        if (e->part_move) {
            Type* bt = e->lhs->type;
            if (is_panic_trace(e)) {
                std::string b = tmp(), t = tmp(), v = tmp();
                return "({ " + ctype(bt) + " " + b + " = " + expr(e->lhs) + "; cx_String* " + t +
                       " = cx_panic_trace_mut(&" + b + ".trace, &" + b + ".raw_trace); cx_String " + v + " = *" + t + "; *" + t +
                       " = (cx_String){0}; " + drop_fn(bt) + "(&" + b + "); " + v + "; })";
            }
            std::string b = tmp(), v = tmp();
            std::string f = b + member(bt, e->field_index);
            return "({ " + ctype(bt) + " " + b + " = " + expr(e->lhs) + "; " + ctype(e->type) + " " + v + " = " + f + "; " +
                   empty_state(e->type, f, handle_inside(e)) + "; " + drop_fn(bt) + "(&" + b + "); " + v + "; })";
        }
        return expr_inner(e);
    }

    // A constant that isn't an integer: its C constant. A `str` constant used as a `String` is a
    // `String` of its bytes, which it doesn't own, as a literal's is.
    std::string const_value(Expr* e) {
        if (uses_) uses_->add_const(e->item);
        std::string name(e->item->c_name);
        if (e->type->kind == TypeKind::string && e->item->declared->kind == TypeKind::str) {
            return "cx_string_lit((const char*)" + name + ".ptr, " + name + ".len)";
        }
        return name;
    }

    std::string expr_inner(Expr* e) {
        if (e->has_bits) {
            if (is_float(e->type)) return float_const(e->type, e->const_bits);
            return int_const(e->type, e->const_bits);
        }
        switch (e->kind) {
            case ExprKind::closure: return closure_value(e);
            case ExprKind::string_lit:
                if (e->type->kind != TypeKind::string) return str_const(literal_text(e));
                if (!e->parts->interpolations.empty()) return string_value(e);
                return "cx_string_lit(" + c_string_literal(literal_text(e)) + ", " + std::to_string(literal_text(e).size()) + ")";
            case ExprKind::name:
            case ExprKind::self:
                if (e->ref == Ref::const_) return const_value(e);
                if (e->ref == Ref::fn) {
                    // A function as a value is its address (D122). As a C function's, an
                    // `@export_c` one's is the function C calls, which checks the runtime first.
                    if (uses_) uses_->add_fn(e->item);
                    if (e->type && e->type->c_abi && e->item->export_c) return export_c_name(e->item);
                    return std::string(e->item->c_name);
                }
                return place(e);
            case ExprKind::unary: return unary(e);
            case ExprKind::binary: return binary(e);
            case ExprKind::call: return call(e);
            case ExprKind::field:
                if (e->ref == Ref::variant) return variant_value(e->type, e->field_index, {});  // `Shape.Empty`
                if (e->ref == Ref::const_) return const_value(e);  // `Point.ORIGIN`
                if (e->ref == Ref::fn) {
                    if (uses_) uses_->add_fn(e->item);
                    return std::string(e->item->c_name);  // `Point.len` as a value (D122)
                }
                return place_or_value(e);
            case ExprKind::index: return place_or_value(e);
            // A `String`'s part is kept, so it's copied, unless the ownership pass saw a `let` keeps
            // it only to look at (CLX-293); a `str`'s is a view of the same bytes.
            case ExprKind::slice:
                if (e->type->kind == TypeKind::list) return list_slice(e);
                return e->type->kind == TypeKind::string ? keep_part(e, slice_view(e)) : slice_view(e);
            case ExprKind::struct_lit: return e->ref == Ref::variant ? record_variant(e) : struct_literal(e);
            case ExprKind::array_lit:
                return e->type->kind == TypeKind::list || e->type->kind == TypeKind::deque ? list_literal(e) : array_literal(e);
            case ExprKind::tuple: return e->parts->elems.empty() ? "" : tuple_literal(e);  // `()` is nothing
            case ExprKind::none_lit:
                if (opt_.release && fn_ && !is_niche_opt(e->type) && approx_bytes(e->type) > 16) {
                    std::string r = tmp();
                    return "({ " + ctype(e->type) + " " + r + "; " + r + ".has = 0; " + r + "; })";
                }
                return "((" + ctype(e->type) + ")" + zeros(e->type) + ")";
            case ExprKind::unwrap: return (is_place(e) && !e->lhs->moves) || (in_temp(e->lhs) && !frames_.empty()) ? place(e) : unwrap(e);
            case ExprKind::try_: return try_value(e);
            case ExprKind::optional_field: return optional_field(e);
            case ExprKind::block:
            case ExprKind::unsafe_block: return block_value(e->block, e->type);
            case ExprKind::if_: return if_value(e);
            case ExprKind::match: return match_value(e);
            case ExprKind::loop: return loop_value(e);
            default: return "/* unsupported */0";
        }
    }

    // Whether a variable is a pointer in C: a view, or one a `parallel for` body or a closure reaches.
    bool is_pointer(const Local* l) const { return l->is_view || par_pointers_.count(l); }

    // A place: a variable, or a field or element of one. Views are pointers in C.
    std::string place(Expr* e) {
        // A constant is a C object of its own, as `NAME.len()` and `Cat.LABEL.len()` of `str`
        // ones read it.
        if (e->ref == Ref::const_) return "(" + expr(e) + ")";
        switch (e->kind) {
            case ExprKind::name:
            case ExprKind::self: {
                const Local* l = e->local;
                if (!is_pointer(l)) return local_name(l);
                // What it points at is used here, so the file needs its type's layout. `sequence`
                // passes a view on to a function without it.
                const Type* t = behind_pointers(l->type);
                if (uses_ && is_named_type(t)) uses_->add_type(t);
                return "(*" + local_name(l) + ")";
            }
            case ExprKind::field: return place_or_value(e, true);
            case ExprKind::index: return place_or_value(e, true);
            case ExprKind::unwrap: {
                const Type* lt = e->lhs->type;
                // `f()!.len()` on a result with no value has nothing to point at.
                if (lt->is_result && lt->item->variants[0].types.empty()) return "(" + unwrap(e) + ")";
                std::string p = tmp(), at = place(e->lhs);
                if (lt->is_result) {
                    return "(*({ __auto_type " + p + " = &" + at + "; if (__builtin_expect(" + p +
                           "->tag != " + int_const(lt->repr, 0) + ", 0)) cx_panic_unwrap_err(" + location(e->span) +
                           "); &" + p + "->u.v0." + variant_field(lt, 0, 0) + "; }))";
                }
                // `at` is written once: a `match` in it has a label, which C allows once in a function.
                return "(*({ __auto_type " + p + " = &" + at + "; if (__builtin_expect(!" + p +
                       (is_niche_opt(e->lhs->type) ? "->v.ptr" : "->has") + ", 0)) cx_panic_unwrap(" + location(e->span) + "); &" + p + "->v; }))";
            }
            default: return "(" + expr(e) + ")";
        }
    }

    // The address of a place, or of a temporary, which a `Copy` value that isn't in one gets here.
    std::string address(Expr* e) { return has_address(e) ? place_address(e) : "&" + temp_of(e); }

    // The same for a pointer that isn't used after the C block it's declared in. An array lives in that block
    // then, as one kept until the statement ends takes room on the stack each time this is called.
    std::string address_inside(Expr* e) {
        if (e->type->kind != TypeKind::array || has_address(e)) return address(e);
        return "((" + ctype(e->type) + "[1]){ " + expr(e) + " })";
    }
    // The address of a place. C has none for a vector's lane, but the lanes are where an array's
    // elements would be.
    std::string place_address(Expr* e) {
        if (e->kind == ExprKind::index && e->lhs->type->kind == TypeKind::simd) {
            Type* v = e->lhs->type;
            return pieces({"((" + ctype(v->elem) + "*)&" + place(e->lhs), " + cx_index(" + expr(e->rhs) + ", " +
                           std::to_string(v->length) + "u, " + location(e->rhs->span) + "))"});
        }
        return "&" + place(e);
    }

    // `m.find(k)`: a pointer to the key's value, or a null one when the key isn't there, from one
    // lookup (CLX-228). The map is found first, then the key, as for `m[k]`. The pointer isn't
    // `const`, since `= mut m.find(k)` changes the value through it.
    std::string find_pointer(Expr* e) {
        Type* at = e->lhs->type;
        if (at->kind == TypeKind::slot_map) {
            if (uses_) uses_->add_slots(at);
            std::string b = tmp(), open, h = tmp();
            if (!late_receiver(e->lhs, {{e->rhs, e->rhs->type}}, b, open)) {
                open = "({ const " + ctype(at) + "* " + b + " = " + address(e->lhs) + "; ";
            }
            return InOrder() << open << "cx_handle " << h << " = " << value(e->rhs, e->rhs->type) << "; " << ctype(at) << "_find(" << b << ", " << h <<
                   "); })";
        }
        std::string vp = ctype(at->elem) + "*";
        std::string b = tmp(), k = tmp(), i = tmp(), open;
        if (!late_receiver(e->lhs, {{e->rhs, e->rhs->type}}, b, open)) {
            open = "({ const " + ctype(at) + "* " + b + " = " + address(e->lhs) + "; ";
        }
        std::string head = InOrder() << open << lookup_ctype(at) << " " << k << " = " << lookup_value(e->rhs, at) << "; ";
        if (at->table == TableKind::sorted) {
            if (uses_) uses_->add_table(at);
            return head + "(" + vp + ")" + ctype(at) + "_at(" + b + ", " + k + "); })";
        }
        std::string found = table_fn("find", at) + "(" + b + ", " + k + ", " + lookup_hash(at, k, e->rhs) + ")";
        if (at->table == TableKind::fastutil) {
            return head + "cx_i64 " + i + " = " + found + "; " + i + " < 0 ? (" + vp + ")0 : (" + vp + ")&" + b + "->slots[" + i + "].f1; })";
        }
        if (at->table == TableKind::java) {
            return head + "cx_i32 " + i + " = " + found + "; " + i + " < 0 ? (" + vp + ")0 : (" + vp + ")&" + b + "->nodes[" + i + "].v.f1; })";
        }
        return head + "cx_usize " + i + " = " + found + "; " + i + " == CX_NOT_FOUND ? (" + vp + ")0 : (" + vp + ")&" +
               own_slot(at, b + "->", i) + ".f1; })";
    }

    // `if let` and `let ... else` of `m.find(k)`: the pointer, in a temporary, and the value it
    // points at, which the pattern matches when the pointer isn't null.
    std::string found_value(Expr* v, Match& m) {
        std::string p = tmp();
        line(ctype(v->lhs->type->elem) + "* " + p + " = " + find_pointer(v) + ";");
        m.tests.push_back(p + " != 0");
        return "(*" + p + ")";
    }

    bool is_panic_type(const Type* t) const {
        return prog_.panic_type && t && t->kind == TypeKind::struct_ && t->item == prog_.panic_type;
    }

    bool handle_inside(const Expr* e) const {
        while (e) {
            if (e->kind == ExprKind::name && e->local && handle_part_views_.count(e->local)) return true;
            const Type* t = e->type;
            while (t && t->kind == TypeKind::pointer) t = t->elem;
            if (t && t->kind == TypeKind::struct_ && t->item && t->item->drop_fn) return true;
            if (e->kind == ExprKind::field && e->ref != Ref::variant && e->ref != Ref::const_ && e->ref != Ref::fn) {
                e = e->lhs;
            } else if (e->kind == ExprKind::index || e->kind == ExprKind::unwrap) {
                e = e->lhs;
            } else {
                break;
            }
        }
        return false;
    }

    bool captured_local(const Local* l) const {
        return l && (l->captured || (fn_ && std::find(fn_->captures.begin(), fn_->captures.end(), l) != fn_->captures.end()));
    }

    bool dead_after_local(const Local* l, const std::string& at) const {
        return l && l->owns && !l->clear_on_move && !captured_local(l) && at == local_name(l);
    }

    bool aliasable_source(const Local* l, const std::string& at) const {
        return l && l->owns && !l->clear_on_move && !l->reassigned && !l->is_loop_var && !l->is_view && !l->is_part_view &&
               !captured_local(l) && !l->stack_parts && at == local_name(l);
    }

    const Local* consumed_root_local(const Expr* value, const Local* hidden) const {
        if (hidden) return hidden;
        return value && value->kind == ExprKind::name ? value->local : nullptr;
    }

    static const Local* place_root_local(const Expr* e) {
        while (e) {
            if (e->kind == ExprKind::name || e->kind == ExprKind::self)
                return e->ref == Ref::local ? e->local : nullptr;
            if (e->kind == ExprKind::field && e->ref != Ref::variant && e->ref != Ref::const_ && !e->has_bits) {
                e = e->lhs;
                continue;
            }
            if (e->kind == ExprKind::index || e->kind == ExprKind::unwrap) {
                e = e->lhs;
                continue;
            }
            return nullptr;
        }
        return nullptr;
    }

    bool consumed_local_dead_after(const Expr* value, const Local* hidden, const std::string& at,
                                   const std::string& unwrap_base = {}) const {
        const std::string& consumed = unwrap_base.empty() ? at : unwrap_base;
        if (hidden) return dead_after_local(hidden, consumed);
        if (value && value->kind == ExprKind::name && value->local) return dead_after_local(value->local, consumed);
        return false;
    }

    bool is_panic_trace(const Expr* e) const {
        return e && e->kind == ExprKind::field && e->ref != Ref::variant && e->ref != Ref::const_ && e->ref != Ref::fn &&
               is_panic_type(e->lhs->type) && e->field_index == prog_.panic_trace_field;
    }

    std::string mut_place(Expr* e) {
        if (is_panic_trace(e)) {
            if (uses_) uses_->add_type(e->lhs->type);
            std::string b = tmp();
            return "(*({ " + ctype(e->lhs->type) + "* " + b + " = &" + mut_place(e->lhs) + "; cx_panic_trace_mut(&" + b +
                   "->trace, &" + b + "->raw_trace); }))";
        }
        return place(e);
    }

    std::string mut_address(Expr* e) { return is_panic_trace(e) ? "&" + mut_place(e) : place_address(e); }

    // A field or an element. With `placed`, that of a value in a temporary is where it is, not a copy.
    std::string place_or_value(Expr* e, bool placed = false) {
        // Part of a SIMD value has no address in C.
        placed = placed && in_temp(e) && !(e->kind == ExprKind::index && e->lhs->type->kind == TypeKind::simd);
        if (is_panic_trace(e)) {
            if (uses_) uses_->add_type(e->lhs->type);
            std::string b = tmp();
            if (is_place(e->lhs)) {
                return "(*({ const " + ctype(e->lhs->type) + "* " + b + " = &" + place(e->lhs) + "; cx_panic_trace_read(&" + b +
                       "->trace, " + b + "->raw_trace); }))";
            }
            return "({ " + ctype(e->lhs->type) + " " + b + " = " + expr(e->lhs) + "; *cx_panic_trace_read(&" + b + ".trace, " +
                   b + ".raw_trace); })";
        }
        if (e->kind == ExprKind::field) {
            if (uses_) uses_->add_type(e->lhs->type);
            std::string base = is_place(e->lhs) || placed ? place(e->lhs) : "(" + expr(e->lhs) + ")";
            return base + member(e->lhs->type, e->field_index);
        }
        // An index can itself move the collection holding the indexed list.
        if (e->rhs && !e->box_value && is_place(e->lhs) && through_memory(e->lhs) &&
            !held_indexes_.count(e->rhs) && disturbs(e->rhs, e->lhs)) {
            std::vector<const Expr*> keys;
            std::string decls;
            hold_indexes(e, e->rhs, decls, keys);
            if (held_indexes_.count(e->rhs)) {
                std::string at = place_address(e);
                for (const Expr* k : keys) held_indexes_.erase(k);
                return "(*" + wrap(decls, at) + ")";
            }
            for (const Expr* k : keys) held_indexes_.erase(k);
        }
        // index
        Type* at = e->lhs->type;
        if (at->kind == TypeKind::map && at->table == TableKind::sorted) {
            if (uses_) uses_->add_table(at);
            std::string b = tmp(), k = tmp(), v = tmp();
            return InOrder() << "(*({ const " << ctype(at) << "* " << b << " = " << address(e->lhs) << "; " << lookup_ctype(at) << " " << k << " = " <<
                   lookup_value(e->rhs, at) << "; " << ctype(at->elem) << "* " << v << " = " << ctype(at) << "_at(" << b << ", " << k <<
                   "); if (__builtin_expect(!" << v << ", 0)) cx_panic_key(" << location(e->rhs->span) << "); " << v << "; }))";
        }
        if (at->kind == TypeKind::map && at->table == TableKind::fastutil) {
            std::string b = tmp(), k = tmp(), i = tmp();
            return InOrder() << "(*({ const " << ctype(at) << "* " << b << " = " << address(e->lhs) << "; " << lookup_ctype(at) << " " << k << " = " <<
                   lookup_value(e->rhs, at) << "; cx_i64 " << i << " = " << table_fn("find", at) << "(" << b << ", " << k << ", " <<
                   lookup_hash(at, k, e->rhs) << "); if (__builtin_expect(" << i << " < 0, 0)) cx_panic_key(" << location(e->rhs->span) << "); &" <<
                   b << "->slots[" << i << "].f1; }))";
        }
        if (at->kind == TypeKind::map && at->table == TableKind::java) {
            std::string b = tmp(), k = tmp(), i = tmp();
            return InOrder() << "(*({ const " << ctype(at) << "* " << b << " = " << address(e->lhs) << "; " << lookup_ctype(at) << " " << k << " = " <<
                   lookup_value(e->rhs, at) << "; cx_i32 " << i << " = " << table_fn("find", at) << "(" << b << ", " << k << ", " <<
                   lookup_hash(at, k, e->rhs) << "); if (__builtin_expect(" << i << " < 0, 0)) cx_panic_key(" << location(e->rhs->span) << "); &" <<
                   b << "->nodes[" << i << "].v.f1; }))";
        }
        if (at->kind == TypeKind::map) {
            // The map is found first, then the key. A key that isn't there panics.
            std::string b = tmp(), k = tmp(), i = tmp();
            return InOrder() << "(*({ const " << ctype(at) << "* " << b << " = " << address(e->lhs) << "; " << lookup_ctype(at) << " " << k << " = " <<
                   lookup_value(e->rhs, at) << "; cx_usize " << i << " = " << table_fn("find", at) << "(" << b << ", " << k << ", " <<
                   lookup_hash(at, k, e->rhs) << "); if (__builtin_expect(" << i << " == CX_NOT_FOUND, 0)) cx_panic_key(" <<
                   location(e->rhs->span) << "); &" << own_slot(at, b + "->", i) << ".f1; }))";
        }
        if (at->kind == TypeKind::slot_map) {
            if (uses_) uses_->add_slots(at);
            // The map is found first, then the handle. A handle whose value was removed panics.
            std::string b = tmp();
            return InOrder() << "(*({ const " << ctype(at) << "* " << b << " = " << address(e->lhs) << "; " << ctype(at) << "_at(" << b << ", " <<
                   value(e->rhs, e->rhs->type) << ", " << location(e->rhs->span) << "); }))";
        }
        if (at->kind == TypeKind::deque) {
            // The deque is found first, then the index, which counts from its first element round
            // its ring (D110).
            std::string b = tmp(), i = tmp(), k = value(e->rhs, e->rhs->type), first;
            if (effects(e->rhs)) {
                // The index can move the first element, so that's read after.
                std::string t = tmp();
                first = "cx_usize " + t + " = " + k + "; ";
                k = t;
            }
            return "(*({ const " + ctype(at) + "* " + b + " = " + address(e->lhs) + "; " + first + "cx_usize " + i + " = " + b +
                   "->head + cx_index(" + k + ", " + b + "->len, " + location(e->rhs->span) + "); &" + b + "->ptr[" + i + " >= " + b +
                   "->cap ? " + i + " - " + b + "->cap : " + i + "]; }))";
        }
        if (e->box_value) {
            if (uses_) uses_->add_type(at);
            // A box's one value, which is always there.
            if (is_place(e->lhs) && !place_has_effects(e->lhs)) return place(e->lhs) + ".ptr[0]";
            std::string b = tmp();
            return "(*({ const " + ctype(at) + "* " + b + " = " + address(e->lhs) + "; &" + b + "->ptr[0]; }))";
        }
        if (at->kind == TypeKind::list) {
            if (uses_) uses_->add_type(at);
            std::string loc = location(e->rhs->span);
            if (is_place(e->lhs) && !place_has_effects(e->lhs) && !effects(e->rhs)) {
                std::string b = place(e->lhs);
                if (unchecked_indices_.count(e)) {
                    if ((e->lhs->kind == ExprKind::name || e->lhs->kind == ExprKind::self) && e->lhs->ref == Ref::local) {
                        auto hp = hoisted_list_ptrs_.find(e->lhs->local);
                        if (hp != hoisted_list_ptrs_.end()) return hp->second + "[" + expr(e->rhs) + "]";
                    }
                    return b + ".ptr[" + expr(e->rhs) + "]";
                }
                if ((e->lhs->kind == ExprKind::name || e->lhs->kind == ExprKind::self) && e->lhs->ref == Ref::local &&
                    e->rhs->kind == ExprKind::name && e->rhs->ref == Ref::local) {
                    auto bf = loop_bounded_by_.find(e->rhs->local);
                    if (bf != loop_bounded_by_.end() && bf->second == e->lhs->local) {
                        auto hp = hoisted_list_ptrs_.find(e->lhs->local);
                        if (hp != hoisted_list_ptrs_.end()) return hp->second + "[" + expr(e->rhs) + "]";
                        return b + ".ptr[" + expr(e->rhs) + "]";
                    }
                }
                return b + ".ptr[cx_index(" + expr(e->rhs) + ", " + b + ".len, " + loc + ")]";
            }
            // The list is found first, then the index, and the list's length read after.
            std::string b = tmp(), i = tmp();
            return InOrder() << "(*({ const " << ctype(at) << "* " << b << " = " << address(e->lhs) << "; cx_usize " << i << " = " <<
                   value(e->rhs, e->rhs->type) << "; &" << b << "->ptr[cx_index(" << i << ", " << b << "->len, " << loc << ")]; }))";
        }
        std::string base;
        std::string decls;
        if (placed && effects(e->rhs)) {
            // The array is found first, then the index.
            std::string b = tmp();
            return pieces({"(*({ " + ctype(at) + "* " + b + " = " + address(e->lhs), "; &" + b + "->v[cx_index(" + expr(e->rhs) + ", " +
                   std::to_string(at->length) + "u, " + location(e->rhs->span) + ")]; }))"});
        }
        if (is_place(e->lhs) || placed) {
            base = place(e->lhs);
            if (effects(e->rhs) && through_memory(e->lhs)) {
                // The array is found first, then the index.
                std::string c = ctype(at), b = tmp(), i = tmp();
                bool simd = at->kind == TypeKind::simd;
                return std::string(simd ? "({ " : "(*({ ") + c + "* " + b + " = (" + c + "*)&" + base + "; cx_usize " + i + " = " +
                       value(e->rhs, e->rhs->type) + "; " + (simd ? "(*" + b + ")[" : "&" + b + "->v[") + "cx_index(" + i + ", " +
                       std::to_string(at->length) + "u, " + location(e->rhs->span) + ")]; })" + (simd ? "" : ")");
            }
        } else if (effects(e->rhs) ? !const_array(e->lhs) : effects(e->lhs) && in_turn({{e->lhs, at}, {e->rhs, e->rhs->type}}, 0)[0]) {
            std::string t = tmp();
            decls = ctype(at) + " " + t + " = " + expr(e->lhs) + "; ";
            base = t;
        } else {
            base = "(" + expr(e->lhs) + ")";
        }
        std::string index;
        std::uint64_t idx_max = 0;
        if (e->rhs->has_bits && e->rhs->const_bits < at->length) {
            index = std::to_string(e->rhs->const_bits);  // checked when compiling
        } else if (expr_max_u64(e->rhs, idx_max) && idx_max < at->length) {
            index = expr(e->rhs);  // statically proven in bounds
        } else {
            // A constant past the end is only in a generic function's instance, in code that may
            // not run for its length, so it's checked when it runs (CLX-323).
            index = "cx_index(" + expr(e->rhs) + ", " + std::to_string(at->length) + "u, " + location(e->rhs->span) + ")";
        }
        if (at->kind == TypeKind::simd) {
            if (!decls.empty()) return "({ " + decls + base + "[" + index + "]; })";
            return base + "[" + index + "]";
        }
        if (!decls.empty()) return "({ " + decls + base + ".v[" + index + "]; })";
        return base + ".v[" + index + "]";
    }

    static std::string simd_unsigned_c(const Type* t) {
        return "cx_u" + std::to_string(t->bits) + "x" + std::to_string(t->length);
    }

    static std::string simd_signed_c(const Type* t) {
        return "cx_i" + std::to_string(t->bits) + "x" + std::to_string(t->length);
    }

    static std::string simd_all_mask(const Type* t) {
        if (t->length >= 32) return "0xFFFFFFFFu";
        return std::to_string((1u << t->length) - 1u) + "u";
    }

    std::string unary(Expr* e) {
        Type* t = e->type;
        std::string x = expr(e->lhs);
        switch (e->op) {
            case Op::neg:
                if (is_float(t) || is_simd_float(t)) return "(-" + x + ")";
                if (is_simd_int(t)) {
                    std::string uc = simd_unsigned_c(t);
                    return "((" + ctype(t) + ")((" + uc + ")(0) - (" + uc + ")" + x + "))";
                }
                return "((" + ctype(t) + ")(0u - (" + wide_unsigned(t) + ")" + x + "))";
            case Op::bit_not:
                if (is_simd_int(t)) return "(~" + x + ")";
                return "((" + ctype(t) + ")~(" + wide_unsigned(t) + ")" + x + ")";
            case Op::log_not: return "(!" + x + ")";
            default: return x;
        }
    }

    std::string binary(Expr* e) {
        Op op = e->op;
        if (op == Op::log_and) return InOrder() << "(" << expr(e->lhs) << " && " << expr(e->rhs) << ")";
        if (op == Op::log_or) return InOrder() << "(" << expr(e->lhs) << " || " << expr(e->rhs) << ")";
        if (op == Op::coalesce) return coalesce(e);
        Type* lt = e->lhs->type;
        Type* rt = e->rhs->type;
        if ((op == Op::eq || op == Op::ne) && lt->kind == TypeKind::optional) return optional_equal(e);
        std::string decls;
        bool ordered = op == Op::lt || op == Op::le || op == Op::gt || op == Op::ge;
        if ((op == Op::eq || op == Op::ne || ordered) && (lt->kind == TypeKind::str || lt->kind == TypeKind::string)) {
            // Text is compared as views, so a part of a `String` isn't copied to be compared.
            std::vector<std::string> v = sequence({{e->lhs, lt, Pass::text}, {e->rhs, rt, Pass::text}}, decls);
            if (!ordered) return wrap(decls, (op == Op::ne ? "(!" : "(") + std::string("cx_str_eq(") + v[0] + ", " + v[1] + "))");
            return wrap(decls, "(cx_str_cmp(" + v[0] + ", " + v[1] + ")" + (op == Op::lt ? " < 0)" : op == Op::le ? " <= 0)" : op == Op::gt ? " > 0)" : " >= 0)"));
        }
        std::vector<std::string> v = sequence({{e->lhs, lt}, {e->rhs, rt}}, decls);
        if (lt->kind == TypeKind::handle) {
            // Its two numbers as one: the index, then the generation (CLX-69).
            return wrap(decls, operate(op, lt, rt, "cx_handle_key(" + v[0] + ")", "cx_handle_key(" + v[1] + ")", e->rhs, e->span));
        }
        if ((op == Op::eq || op == Op::ne) && eq_glue(lt)) {
            return wrap(decls, (op == Op::ne ? "(!" : "(") + equal(lt, v[0], v[1]) + ")");
        }
        if (ordered && has_cmp_glue(lt)) {
            return wrap(decls, "(" + compare(lt, v[0], v[1]) + (op == Op::lt ? " < 0)" : op == Op::le ? " <= 0)" : op == Op::gt ? " > 0)" : " >= 0)"));
        }
        return wrap(decls, operate(op, lt, rt, v[0], v[1], e->rhs, e->span));
    }

    // Whether `a` and `b`, of type `t`, are equal. For an optional they must be places.
    std::string equal(const Type* t, const std::string& a, const std::string& b, bool lv = false) {
        auto glue_equal = [&]() {
            std::string fn = eq_fn(t);
            if (lv) return fn + "(&(" + a + "), &(" + b + "))";
            std::string x = tmp(), y = tmp(), type = ctype(t);
            return "({ " + type + " " + x + " = (" + a + "); " + type + " " + y + " = (" + b + "); " + fn + "(&" + x +
                   ", &" + y + "); })";
        };
        if (hand(t, prop_equal)) return glue_equal();
        switch (t->kind) {
            case TypeKind::str: return "cx_str_eq(" + a + ", " + b + ")";
            case TypeKind::string: return "cx_str_eq(cx_sv(" + a + "), cx_sv(" + b + "))";
            case TypeKind::optional:
                if (is_niche_opt(t)) {
                    return "((" + a + ".v.ptr != 0) == (" + b + ".v.ptr != 0) && (!" + a + ".v.ptr || " + equal(t->elem, a + ".v", b + ".v", lv) + "))";
                }
                return "(" + a + ".has == " + b + ".has && (!" + a + ".has || " + equal(t->elem, a + ".v", b + ".v", lv) + "))";
            case TypeKind::enum_:
                if (t->has_data) return glue_equal();
                return "(" + a + " == " + b + ")";
            case TypeKind::struct_: case TypeKind::tuple: case TypeKind::array: case TypeKind::list:
            case TypeKind::deque: case TypeKind::map: case TypeKind::set: case TypeKind::slot_map:
                return glue_equal();
            case TypeKind::handle: return "(cx_handle_key(" + a + ") == cx_handle_key(" + b + "))";
            case TypeKind::simd: {
                std::string m = "cx_simd_movemask_i" + std::to_string(t->bits) + "x" + std::to_string(t->length);
                return "(" + m + "((" + a + ") == (" + b + ")) == " + simd_all_mask(t) + ")";
            }
            default: return "(" + a + " == " + b + ")";
        }
    }

    // `a op b` on already-evaluated operands.
    std::string operate(Op op, Type* lt, Type* rt, const std::string& a, const std::string& b, const Expr* rhs,
                        Span span) {
        std::string c = ctype(lt);
        if (is_simd(lt)) {
            if (op == Op::eq) return equal(lt, a, b);
            if (op == Op::ne) return "(!" + equal(lt, a, b) + ")";
            if (is_simd_float(lt)) {
                switch (op) {
                    case Op::add: return "(" + a + " + " + b + ")";
                    case Op::sub: return "(" + a + " - " + b + ")";
                    case Op::mul: return "(" + a + " * " + b + ")";
                    case Op::div: return "(" + a + " / " + b + ")";
                    default: return "(" + c + "){0}";
                }
            }
            std::string uc = simd_unsigned_c(lt);
            switch (op) {
                case Op::add: return "((" + c + ")((" + uc + ")" + a + " + (" + uc + ")" + b + "))";
                case Op::sub: return "((" + c + ")((" + uc + ")" + a + " - (" + uc + ")" + b + "))";
                case Op::mul: return "((" + c + ")((" + uc + ")" + a + " * (" + uc + ")" + b + "))";
                case Op::bit_and: return "(" + a + " & " + b + ")";
                case Op::bit_or: return "(" + a + " | " + b + ")";
                case Op::bit_xor: return "(" + a + " ^ " + b + ")";
                case Op::shl:
                case Op::shr:
                case Op::ushr: {
                    std::string mask = std::to_string(lt->bits - 1) + "u";
                    std::string shift = is_simd_int(rt)
                        ? "((" + uc + ")" + b + " & (" + uc + ")(" + mask + "))"
                        : rhs->has_bits
                            ? "(" + uc + ")(" + std::to_string(rhs->const_bits) + "u)"
                            : "(" + uc + ")((cx_u32)" + b + " & " + mask + ")";
                    if (op == Op::shl) return "((" + c + ")((" + uc + ")" + a + " << " + shift + "))";
                    if (op == Op::shr && lt->is_signed) return "(" + a + " >> (" + c + ")" + shift + ")";
                    return "((" + c + ")((" + uc + ")" + a + " >> " + shift + "))";
                }
                default: return "(" + c + "){0}";
            }
        }
        switch (op) {
            case Op::eq: return "(" + a + " == " + b + ")";
            case Op::ne: return "(" + a + " != " + b + ")";
            case Op::lt: return "(" + a + " < " + b + ")";
            case Op::le: return "(" + a + " <= " + b + ")";
            case Op::gt: return "(" + a + " > " + b + ")";
            case Op::ge: return "(" + a + " >= " + b + ")";
            default: break;
        }
        if (is_float(lt)) {
            switch (op) {
                case Op::add: return "(" + a + " + " + b + ")";
                case Op::sub: return "(" + a + " - " + b + ")";
                case Op::mul: return "(" + a + " * " + b + ")";
                case Op::div: return "(" + a + " / " + b + ")";
                case Op::rem: return std::string(lt->bits == 32 ? "__builtin_fmodf(" : "__builtin_fmod(") + a + ", " + b + ")";
                default: return "0";
            }
        }
        std::string u = wide_unsigned(lt);
        switch (op) {
            case Op::add: return "((" + c + ")((" + u + ")" + a + " + (" + u + ")" + b + "))";
            case Op::sub: return "((" + c + ")((" + u + ")" + a + " - (" + u + ")" + b + "))";
            case Op::mul: return "((" + c + ")((" + u + ")" + a + " * (" + u + ")" + b + "))";
            case Op::div:
            case Op::rem: {
                std::string name = std::string(op == Op::div ? "cx_div_" : "cx_rem_") + helper(lt);
                if (rhs->has_bits) {
                    // A constant divisor isn't zero (the checker made sure). It can still be -1.
                    auto d = static_cast<std::int64_t>(rhs->const_bits);
                    if (!lt->is_signed || d != -1) return "((" + c + ")(" + a + (op == Op::div ? " / " : " % ") + b + "))";
                }
                // Let the C optimizer share the reciprocal across iterations. Keep
                // the zero test at the use, including for a loop that never runs.
                if (op == Op::rem && loop_depth_ && !lt->is_signed && !lt->is_usize && lt->bits == 32 &&
                    rhs->span.file == loop_span_.file && rhs->span.begin >= loop_span_.begin &&
                    rhs->kind == ExprKind::name && rhs->ref == Ref::local && rhs->local) {
                    const Local* l = rhs->local;
                    bool before = l->is_param || (l->span.file == loop_span_.file && l->span.end <= loop_span_.begin);
                    if (before && !l->is_loop_var && !l->is_var && !l->is_view && !l->is_part_view &&
                        l->mode != ParamMode::mut && !l->addressed && !l->captured && !l->reassigned && !l->mutated) {
                        name = "cx_rem_loop_u32";
                    }
                }
                return name + "(" + a + ", " + b + ", " + location(span) + ")";
            }
            case Op::bit_and: return "((" + c + ")(" + a + " & " + b + "))";
            case Op::bit_or: return "((" + c + ")(" + a + " | " + b + "))";
            case Op::bit_xor: return "((" + c + ")(" + a + " ^ " + b + "))";
            case Op::shl:
            case Op::shr:
            case Op::ushr: {
                // A variable count is masked to the width, as Java does; `usize`'s is the target's.
                std::string mask = lt->is_usize ? "(cx_u32)(sizeof(cx_usize) * 8 - 1)" : lt->bits == 64 ? "63u" : "31u";
                std::string count = rhs->has_bits ? std::to_string(rhs->const_bits) : "((cx_u32)" + b + " & " + mask + ")";
                (void)rt;
                if (op == Op::shl) return "((" + c + ")((" + u + ")" + a + " << " + count + "))";
                if (op == Op::shr) return "((" + c + ")(" + a + " >> " + count + "))";
                return "((" + c + ")((" + u + ")" + a + " >> " + count + "))";
            }
            default: return "0";
        }
    }

    // `f().context(text)`: `f`'s result, with its error made an `Error` that holds `text` too. The
    // text is worked out in the unlikely branch, so a call that succeeds builds none (CLX-95).
    std::string context_value(Expr* e) {
        const Type* in = e->callee->lhs->type;
        const Type* out = e->type;
        Item* conv = e->item;
        if (uses_) uses_->add_fn(conv);
        std::string t = tmp(), r = tmp();
        std::string call = expr(e->callee->lhs);
        Expr* text = e->args[0].value;
        ExprKind k = text->kind;
        std::string words;
        if (k == ExprKind::name || k == ExprKind::field || k == ExprKind::index || k == ExprKind::self) {
            // A place is only read, so the error gets a copy.
            std::string v = tmp();
            words = "({ cx_String " + v + " = " + expr(text) + "; cx_copy_String(&" + v + "); })";
        } else {
            words = value(text, text->type);
        }
        std::string err = t + ".u.v1." + variant_field(in, 1, 0);
        std::string ok = in->item->variants[0].types.empty()
                             ? variant_value(out, 0, {})
                             : variant_value(out, 0, {t + ".u.v0." + variant_field(in, 0, 0)});
        return "({ " + ctype(in) + " " + t + " = " + call + "; " + ctype(out) + " " + r + "; if (__builtin_expect(" + t +
               ".tag != " + int_const(in->repr, 0) + ", 0)) " + r + " = " +
               variant_value(out, 1, {call_hand(conv, {err.c_str(), words.c_str()})}) + "; else " + r + " = " + ok + "; " + r +
               "; })";
    }

    std::string call(Expr* e) {
        switch (e->call) {
            case CallKind::builtin: return builtin(e);
            case CallKind::convert: return conversion(e);
            case CallKind::context: return context_value(e);
            case CallKind::construct:
                // `OpenHashMap<K, V>(n, f)`: fastutil's table for `n` keys at the load factor `f`, 0.75
                // if it isn't given (D107).
                if (!e->args.empty() && is_table(e->type) && e->type->table == TableKind::fastutil) {
                    std::string n = tmp(), f = tmp();
                    return InOrder() << "({ cx_usize " << n << " = " << value(e->args[0].value, e->args[0].value->type) << "; cx_f32 " << f << " = " <<
                           (e->args.size() > 1 ? value(e->args[1].value, e->args[1].value->type) : std::string("0.75f")) << "; (" <<
                           ctype(e->type) << "){ .h = cx_oh_new(" << n << ", " << f << ", " << location(e->span) << ") }; })";
                }
                // `JavaHashMap<K, V>(n)`: Java's first table has room for `n`.
                if (!e->args.empty() && is_table(e->type) && e->type->table == TableKind::java) {
                    return "((" + ctype(e->type) + "){ .thr = cx_jt_size_for(" + value(e->args[0].value, e->args[0].value->type) + ") })";
                }
                if (e->type->kind == TypeKind::arena) {
                    return "cx_arena_new(" + (e->args.empty() ? std::string("0") : value(e->args[0].value, e->args[0].value->type)) + ")";
                }
                // `Receiver<T>()`: the queue keeps its messages' size, and how to drop the ones nobody takes.
                if (e->type->kind == TypeKind::receiver) {
                    Type* m = e->type->elem;
                    return "cx_queue_new(sizeof(" + ctype(m) + "), " +
                           (is_copy(m) ? std::string("0") : "(void (*)(void*))" + drop_fn(m)) + ")";
                }
                return construct(e->type);
            case CallKind::prim_method: return prim_method(e);
            case CallKind::prim_static: return prim_static(e);
            case CallKind::variant: return variant_call(e);
            case CallKind::some:
                return "(" + opt_some_init(e->type, ctype(e->type), value(e->args[0].value, e->type->elem)) + ")";
            case CallKind::try_from: return try_from(e);
            case CallKind::builtin_method: return builtin_method(e);
            case CallKind::fn:
            case CallKind::method: return fn_call(e);
            case CallKind::value: return value_call(e);
            case CallKind::dyn: return dyn_call(e);
            default: return "0";
        }
    }

    std::string fn_call(Expr* e) {
        Item* f = e->item;
        // Arguments run in the order they're written, which named arguments can make different
        // from the parameters' order.
        std::vector<Expr*> source;
        if (e->call == CallKind::method) source.push_back(e->callee->lhs);
        for (const Arg& a : e->args) source.push_back(a.value);
        std::vector<Operand> ops;
        std::vector<std::size_t> param_of;
        for (Expr* x : source) {
            std::size_t p = 0;
            for (std::size_t i = 0; i < e->ordered_args.size(); i++) {
                if (e->ordered_args[i] == x) p = i;
            }
            const Local* l = f->params[p].local;
            Pass pass = l->is_view ? (l->mode == ParamMode::mut ? Pass::mut_address : Pass::address) : Pass::value;
            ops.push_back({x, l->type, pass});
            param_of.push_back(p);
        }
        // Then the defaults of the parameters it leaves out, which are constants (CLX-111).
        for (std::size_t i = 0; i < e->ordered_args.size(); i++) {
            Expr* x = e->ordered_args[i];
            if (std::find(source.begin(), source.end(), x) != source.end()) continue;
            const Local* l = f->params[i].local;
            Pass pass = l->is_view ? (l->mode == ParamMode::mut ? Pass::mut_address : Pass::address) : Pass::value;
            ops.push_back({x, l->type, pass});
            param_of.push_back(i);
        }
        std::string decls;
        std::vector<std::string> v = sequence(ops, decls);
        std::vector<std::string> by_param(f->params.size());
        for (std::size_t i = 0; i < v.size(); i++) by_param[param_of[i]] = v[i];
        if (int h = hint_builtin(f)) {
            if (h == 1 || h == 2) return wrap(decls, "(cx_bool)__builtin_expect((" + by_param[0] + "), " + (h == 1 ? "1" : "0") + ")");
            if (h == 3 || h == 4 || h == 5) {
                const char* ord = h == 3 ? "__ATOMIC_ACQUIRE" : h == 4 ? "__ATOMIC_RELEASE" : "__ATOMIC_SEQ_CST";
                return wrap(decls, std::string("({ __atomic_thread_fence(") + ord + "); (void)0; })");
            }
            if (h == 7) return wrap(decls, "({ CX_SPIN_PAUSE(); (void)0; })");
            if (h == 6) {
                if (f->result_type->kind == TypeKind::unit) return wrap(decls, "(void)0");
                std::string u = tmp();
                return wrap(decls, "({ " + ctype(f->result_type) + " " + u + "; " + u + "; })");
            }
        }
        if (uses_) uses_->add_fn(f);
        if (again_ == e) return next_turn(decls, by_param);
        std::string s = std::string(f->c_name) + "(";
        for (std::size_t i = 0; i < by_param.size(); i++) {
            if (i) s += ", ";
            s += by_param[i];
        }
        // A function whose panics name its caller gets this call's place, or the place its own
        // caller gave it.
        if (f->track_caller) s += (by_param.empty() ? "" : ", ") + caller_arg(e->span);
        return wrap(decls, s + ")");
    }

    // `f(x)` through a function value (D122): the value first, then the arguments, each passed
    // as the type's mode says.
    std::string value_call(Expr* e) {
        // A closure's function, called with the addresses it reads first (CLX-98).
        Type* ct = e->callee->type;
        bool closure = ct->kind == TypeKind::closure;
        Type* ft = closure ? ct->call : ct;
        std::vector<Operand> ops;
        ops.push_back({e->callee, ct, Pass::value});
        for (std::size_t i = 0; i < e->args.size(); i++) {
            auto m = static_cast<ParamMode>(ft->modes[i]);
            Pass pass = m == ParamMode::mut ? Pass::mut_address
                                            : (m == ParamMode::read && is_view_type(ft->elems[i]) ? Pass::address : Pass::value);
            ops.push_back({e->args[i].value, ft->elems[i], pass});
        }
        std::string decls;
        std::vector<std::string> v = sequence(ops, decls);
        if (closure) {
            if (uses_) uses_->add_fn(ct->item);
            std::string s = std::string(ct->item->c_name) + "(" + v[0];
            for (std::size_t i = 1; i < v.size(); i++) s += ", " + v[i];
            return wrap(decls, s + ")");
        }
        std::string s = "(" + v[0] + ")(";
        for (std::size_t i = 1; i < v.size(); i++) s += (i > 1 ? ", " : "") + v[i];
        return wrap(decls, s + ")");
    }

    // `|x| ...` as a value: the addresses of what it captures, or for a plain `fn(...)`, its
    // function (CLX-98).
    std::string closure_value(Expr* e) {
        Item* f = e->item;
        if (uses_) uses_->add_fn(f);
        if (f->plain) return std::string(f->c_name);
        if (f->captures.empty()) return "((const void* const*)0)";
        std::string s = "((const void* const[]){";
        for (std::size_t k = 0; k < f->captures.size(); k++) {
            Local* l = f->captures[k];
            Expr name;
            name.kind = ExprKind::name;
            name.ref = Ref::local;
            name.local = l;
            name.type = l->type;
            s += (k ? ", " : " ") + std::string("(const void*)&") + place(&name);
        }
        return s + " })";
    }

    // A call of what a method such as `map` was given (CLX-98), of type `ft`, whose value is in
    // `fv`: a closure's function, given the addresses it reads, or a function value.
    std::string call_given(const Type* ft, const std::string& fv, const std::vector<std::string>& args) {
        bool closure = ft->kind == TypeKind::closure;
        std::string s;
        if (closure) {
            if (uses_) uses_->add_fn(ft->item);
            s = std::string(ft->item->c_name) + "(" + fv;
        } else {
            s = "(" + fv + ")(";
        }
        for (std::size_t i = 0; i < args.size(); i++) s += (closure || i ? ", " : "") + args[i];
        return s + ")";
    }

    // The element at the place `x`, of type `t`, as a closure's parameter takes it: its address,
    // for a view type, as a read parameter is passed.
    static std::string given(const Type* t, const std::string& x) { return is_view_type(t) ? "&" + x : x; }

    // The sort that `sort_by` or `sort_by_key` calls with what it was given, of type `ft`, on a
    // list of `et`: a stable one of the file's own, for each closure or each type of function
    // value, whose comparison calls it. It takes what the closure reads, or the function value's
    // address, last.
    std::string sort_by_fn(Expr* e, const Type* ft, const Type* et) {
        bool closure = ft->kind == TypeKind::closure;
        const void* key = closure ? static_cast<const void*>(ft->item) : static_cast<const void*>(ft);
        std::string name = "cx_sortby_" + (closure ? std::string(ft->item->c_name) : part(ft));
        auto a = [&](const char* x) { return is_view_type(et) ? std::string(x) : "(*" + std::string(x) + ")"; };
        std::string fv = closure ? "cx_env" : "(*(" + ctype(ft) + " const*)cx_env)";
        std::string less_text;
        if (e->bmethod == BMethod::sort_by) {
            // `Ordering.Less` is 0.
            less_text = "(" + call_given(ft, fv, {a("cx_sa"), a("cx_sb")}) + " == 0)";
        } else {
            const Type* kt = closure ? ft->call->elem : ft->elem;
            std::string k = ctype(kt);
            less_text = InOrder() << "({ " << k << " cx_ka = " << call_given(ft, fv, {a("cx_sa")}) << "; " << k << " cx_kb = " <<
                        call_given(ft, fv, {a("cx_sb")}) << "; " << less(kt, "cx_ka", "cx_kb") << "; })";
        }
        if (uses_) uses_->add_sort_by(key);
        std::string body = "#define CX_SORT_STABLE\n#define CX_SORT_ENV\n#define CX_SORT_T " + ctype(et) + "\n#define CX_SORT_NAME " +
                           name + "\n#define CX_SORT_LESS(cx_sa, cx_sb) " + less_text + "\n#define CX_SORT_STATIC\n" +
                           no_debug("#include \"calx_sort.h\"\n");
        std::unique_lock<std::mutex> lock(sort_by_mu_, std::defer_lock);
        if (parallel_) lock.lock();
        sort_by_bodies_[key] = std::move(body);
        return name;
    }

    // Whether `ft`, given to `sort_by` on a list of floats `et`, is the closure `|a, b|
    // a.total_cmp(b)`, 1, or `|a, b| b.total_cmp(a)`, 2, and nothing else, which the runtime sorts
    // as their bits, five times as fast as the stable sort calling it (CLX-292); or 0.
    static int total_cmp_sort(const Type* ft, const Type* et) {
        if (ft->kind != TypeKind::closure || !is_float(et) || !ft->item) return 0;
        const Item* c = ft->item;
        if (c->params.size() != 2 || !c->body) return 0;
        // A closure's expression is its body's value, or the one statement returning it.
        const Expr* t = c->body->tail;
        if (!t && c->body->stmts.size() == 1 && c->body->stmts[0]->kind == StmtKind::return_) t = c->body->stmts[0]->value;
        else if (!t || c->body->stmts.size() != 0) return 0;
        if (!t || t->kind != ExprKind::call || t->prim != PrimMethod::total_cmp || t->args.size() != 1 || !t->callee) return 0;
        const Expr* r = t->callee->lhs;
        const Expr* a = t->args[0].value;
        if (!r || !a || r->kind != ExprKind::name || a->kind != ExprKind::name || !r->local || !a->local) return 0;
        const Local* p0 = c->params[0].local;
        const Local* p1 = c->params[1].local;
        if (!p0 || !p1) return 0;
        if (r->local == p0 && a->local == p1) return 1;
        if (r->local == p1 && a->local == p0) return 2;
        return 0;
    }

    // `xs.map(|x| ...)` and the other methods of a list that call a closure on its elements: the
    // list, then the closure's captures, then a loop over the elements (CLX-98).
    std::string list_closure_method(Expr* e) {
        Expr* recv = e->callee->lhs;
        Type* t = recv->type;
        Type* et = t->elem;
        Expr* fa = e->args[0].value;
        const Type* ft = fa->type;
        BMethod b = e->bmethod;
        bool changes = b == BMethod::list_retain || b == BMethod::sort_by || b == BMethod::sort_by_key;
        std::string decls;
        std::vector<std::string> ops = sequence({{recv, t, Pass::address}, {fa, fa->type, Pass::value}}, decls);
        std::string l = ctype(t), el = ctype(et), p = tmp(), f = tmp(), i = tmp(), r = tmp();
        std::string out = "({ " + decls + (changes ? "" : "const ") + l + "* " + p + " = " + ops[0] + "; " + ctype(ft) + " " + f +
                          " = " + ops[1] + "; ";
        // An array's elements are `v`, a constant number of them (CLX-142).
        bool array = t->kind == TypeKind::array;
        std::string ptr = p + (array ? "->v" : "->ptr"), len = array ? "((cx_usize)" + std::to_string(t->length) + ")" : p + "->len";
        std::string x = ptr + "[" + i + "]";
        std::string call = b == BMethod::sort_by || b == BMethod::sort_by_key ? "" : call_given(ft, f, {given(et, x)});
        std::string loop = "for (cx_usize " + i + " = 0; " + i + " < " + len + "; " + i + "++) ";
        std::string copy = is_copy(et) ? x : copy_fn(et) + "(&" + x + ")";
        switch (b) {
            case BMethod::list_map: {
                // An array's is an array, with nothing allocated for it.
                if (array) return out + ctype(e->type) + " " + r + "; " + loop + r + ".v[" + i + "] = " + call + "; " + r + "; })";
                // The new list is the old one's length, and each element is the closure's value.
                Type* ut = e->type->elem;
                std::string u = ctype(ut);
                return out + ctype(e->type) + " " + r + " = " + zeros(e->type) + "; if (" + p + "->len) { " + r + ".ptr = (" + u + "*)cx_alloc(" + p +
                       "->len * sizeof(" + u + ")); " + r + ".cap = " + p + "->len; } " + loop + r + ".ptr[" + i + "] = " + call +
                       "; " + r + ".len = " + p + "->len; " + r + "; })";
            }
            case BMethod::list_filter:
                return out + ctype(e->type) + " " + r + " = " + zeros(e->type) + "; " + loop + "if (" + call + ") { if (" + r + ".len == " + r +
                       ".cap) " + r + ".ptr = (" + el + "*)cx_grow(" + r + ".ptr, &" + r + ".cap, " + r + ".len, 1, sizeof(" + el +
                       ")); " + r + ".ptr[" + r + ".len++] = " + copy + "; } " + r + "; })";
            case BMethod::list_retain: {
                // What's kept moves down over what isn't, which is dropped.
                std::string w = tmp();
                std::string drop = is_copy(et) ? "" : " else " + drop_fn(et) + "(&" + x + ");";
                return out + "cx_usize " + w + " = 0; " + loop + "{ if (" + call + ") " + p + "->ptr[" + w + "++] = " + x + ";" + drop +
                       " } " + p + "->len = " + w + "; })";
            }
            case BMethod::list_any:
                return out + "cx_bool " + r + " = 0; " + loop + "if (" + call + ") { " + r + " = 1; break; } " + r + "; })";
            case BMethod::list_all:
                return out + "cx_bool " + r + " = 1; " + loop + "if (!(" + call + ")) { " + r + " = 0; break; } " + r + "; })";
            case BMethod::list_count:
                return out + "cx_usize " + r + " = 0; " + loop + r + " += (" + call + ") != 0; " + r + "; })";
            case BMethod::list_find:
                return out + ctype(e->type) + " " + r + " = " + zeros(e->type) + "; " + loop + "if (" + call + ") { " + r + ".v = " + copy + "; " +
                       opt_mark_has(e->type, r) + "break; } " + r + "; })";
            case BMethod::list_position:
                return out + ctype(e->type) + " " + r + " = " + zeros(e->type) + "; " + loop + "if (" + call + ") { " + r + ".v = " + i + "; " + r +
                       ".has = 1; break; } " + r + "; })";
            case BMethod::sort_by: case BMethod::sort_by_key: {
                // Floats by `total_cmp`, ascending or descending, are radix sorted as their bits.
                if (int way = b == BMethod::sort_by ? total_cmp_sort(ft, et) : 0) {
                    return out + "cx_sort_total_" + helper(et) + "(" + ptr + ", " + len + ", " + (way == 2 ? "1" : "0") + "); })";
                }
                std::string env = ft->kind == TypeKind::closure ? f : "(const void* const*)&" + f;
                return out + sort_by_fn(e, ft, et) + "(" + ptr + ", " + len + ", " + location(e->span) + ", " + env + "); })";
            }
            default: return "0";
        }
    }

    // `opt.map(|x| ...)`: the closure's value for the optional's, or `none`.
    std::string optional_map(Expr* e) {
        Expr* recv = e->callee->lhs;
        Type* t = recv->type;
        Expr* fa = e->args[0].value;
        const Type* ft = fa->type;
        std::string decls;
        std::vector<std::string> ops = sequence({{recv, t, Pass::address}, {fa, fa->type, Pass::value}}, decls);
        std::string p = tmp(), f = tmp(), r = tmp(), o = ctype(e->type);
        return "({ " + decls + "const " + ctype(t) + "* " + p + " = " + ops[0] + "; " + ctype(ft) + " " + f + " = " + ops[1] + "; " +
               o + " " + r + " = " + zeros(e->type) + "; if (" + opt_has(t, p, true) + ") { " + r + ".v = " + call_given(ft, f, {given(t->elem, p + "->v")}) + "; " +
               opt_mark_has(e->type, r) + "} " + r + "; })";
    }

    std::string construct(Type* t) {
        if (t->kind == TypeKind::string || t->kind == TypeKind::list || t->kind == TypeKind::deque || t->kind == TypeKind::slot_map) {
            return "((" + ctype(t) + "){0})";
        }
        // An empty table points at the shared control bytes, so a lookup needs no check for it.
        if (is_table(t) && !own_table(t)) return "((" + ctype(t) + "){0})";
        if (is_table(t)) return "((" + ctype(t) + "){ .ctrl = (cx_u8*)cx_table_empty })";
        std::string s = "((" + ctype(t) + "){";
        bool first = true;
        for (const FieldDecl& f : t->item->fields) {
            s += first ? " ." : ", .";
            first = false;
            s += ident(f.name) + " = " + expr(f.default_value);
        }
        return s + " })";
    }

    std::string struct_literal(Expr* e) {
        Type* t = e->type;
        Item* s = t->item;
        // Field values run in the order they're written.
        std::vector<Operand> ops;
        std::vector<std::uint32_t> index;
        for (const FieldInit& f : e->parts->fields) {
            for (std::uint32_t i = 0; i < s->fields.size(); i++) {
                if (s->fields[i].name == f.name && e->parts->elems[i] == f.value) {
                    ops.push_back({f.value, s->fields[i].resolved});
                    index.push_back(i);
                }
            }
        }
        std::string decls;
        std::vector<std::string> v = sequence(ops, decls);
        std::vector<std::string> by_field(s->fields.size());
        for (std::size_t i = 0; i < v.size(); i++) by_field[index[i]] = v[i];
        if (s->c_union) {
            // C leaves the bytes past the field it's given as they were. They're zero here, so what
            // C gets doesn't depend on what was on the stack.
            std::string r = tmp();
            return wrap(decls, "({ " + ctype(t) + " " + r + "; __builtin_memset(&" + r + ", 0, sizeof " + r + "); " + r + "." +
                                   ident(s->fields[index[0]].name) + " = " + v[0] + "; " + r + "; })");
        }
        std::string out = "((" + ctype(t) + "){";
        for (std::uint32_t i = 0; i < s->fields.size(); i++) {
            out += i ? ", ." : " .";
            out += ident(s->fields[i].name) + " = ";
            out += by_field[i].empty() ? expr(s->fields[i].default_value) : by_field[i];
        }
        return wrap(decls, out + " })");
    }

    // A variant of an enum with data, from its values in order. Inside functions, skip
    // zero-initializing the inactive union tail when the enum is larger than this variant (CLX-601).
    std::string variant_value(const Type* t, std::uint32_t i, const std::vector<std::string>& values) {
        if (opt_.release && fn_ && t->has_data) {
            std::size_t total = approx_bytes(t);
            if (total > 16) {
                const VariantDecl& vd = t->item->variants[i];
                std::size_t vsize = 0;
                for (const Type* ft : vd.types) vsize += approx_bytes(ft);
                if (total > vsize + 8) {
                    std::string r = tmp();
                    std::string s = "({ " + ctype(t) + " " + r + "; " + r + ".tag = " + int_const(t->repr, vd.tag) + "; ";
                    for (std::size_t k = 0; k < values.size(); k++) {
                        if (!values[k].empty()) {
                            s += r + ".u.v" + std::to_string(i) + "." + variant_field(t, i, k) + " = " + values[k] + "; ";
                        }
                    }
                    return s + r + "; })";
                }
            }
        }
        std::string s = "((" + ctype(t) + "){ .tag = " + int_const(t->repr, t->item->variants[i].tag);
        if (!values.empty()) {
            s += ", .u.v" + std::to_string(i) + " = {";
            for (std::size_t k = 0; k < values.size(); k++) s += (k ? ", ." : " .") + variant_field(t, i, k) + " = " + values[k];
            s += " }";
        }
        return s + " })";
    }

    // `Shape.Circle(r)`
    std::string variant_call(Expr* e) {
        const VariantDecl& v = e->type->item->variants[e->field_index];
        std::vector<Operand> ops;
        for (std::size_t k = 0; k < e->ordered_args.size(); k++) ops.push_back({e->ordered_args[k], v.types[k]});
        std::string decls;
        std::vector<std::string> values = sequence(ops, decls);
        return wrap(decls, variant_value(e->type, e->field_index, values));
    }

    // `Shape.Rect { w: 1.0, h: 2.0 }`: the values run in the order they're written.
    std::string record_variant(Expr* e) {
        const Type* t = e->type;
        const VariantDecl& v = t->item->variants[e->field_index];
        std::vector<Operand> ops;
        std::vector<std::uint32_t> index;
        for (const FieldInit& f : e->parts->fields) {
            for (std::uint32_t i = 0; i < v.fields.size(); i++) {
                if (v.fields[i].name == f.name && e->parts->elems[i] == f.value) {
                    ops.push_back({f.value, v.fields[i].resolved});
                    index.push_back(i);
                }
            }
        }
        std::string decls;
        std::vector<std::string> values = sequence(ops, decls);
        std::vector<std::string> by_field(v.fields.size());
        for (std::size_t i = 0; i < values.size(); i++) by_field[index[i]] = values[i];
        return wrap(decls, variant_value(t, e->field_index, by_field));
    }

    std::string tuple_literal(Expr* e) {
        Type* t = e->type;
        std::vector<Operand> ops;
        for (std::size_t i = 0; i < e->parts->elems.size(); i++) ops.push_back({e->parts->elems[i], t->elems[i]});
        std::string decls;
        std::vector<std::string> v = sequence(ops, decls);
        std::string out = "((" + ctype(t) + "){";
        for (std::size_t i = 0; i < v.size(); i++) out += (i ? ", .f" : " .f") + std::to_string(i) + " = " + v[i];
        return wrap(decls, out + " })");
    }

    // `a!`: the value, or a panic for `none`.
    // The value in a result that's `ok`, as C after the statements in `s`.
    std::string ok_value(const Type* rt, const std::string& t) {
        if (rt->item->variants[0].types.empty()) return "";
        return t + ".u.v0." + variant_field(rt, 0, 0) + "; ";
    }

    // `try f()`: the call's value, or else its error returned from this function, after the
    // drops a `return` here would do.
    std::string try_value(Expr* e) {
        const Type* rt = e->lhs->type;
        Type* fr = fn_->result_type;
        std::string t = tmp();
        std::string call = expr(e->lhs);
        indent_++;
        std::string leave = capture([&] {
            std::string r = tmp();
            std::string err = t + ".u.v1." + variant_field(rt, 1, 0);
            // The function's error type has a `From` for the call's: `AppError.from(err)` (D103).
            if (Item* conv = e->item) {
                if (uses_) uses_->add_fn(conv);
                err = call_hand(conv, {err.c_str()});
            }
            line(ctype(fr) + " " + r + " = " + variant_value(fr, 1, {err}) + ";");
            exit_drops(0, e->parts->exit_drops);
            write_back();
            line("return " + r + ";");
        });
        indent_--;
        return "({ " + ctype(rt) + " " + t + " = " + call + "; if (__builtin_expect(" + t + ".tag != " +
               int_const(rt->repr, 0) + ", 0)) {\n" + leave + std::string(static_cast<std::size_t>(indent_) * 4, ' ') +
               "} " + ok_value(rt, t) + "})";
    }

    std::string unwrap(Expr* e) {
        std::string t = tmp();
        if (e->lhs->type->is_result) {
            const Type* rt = e->lhs->type;
            return "({ " + ctype(rt) + " " + t + " = " + expr(e->lhs) + "; if (__builtin_expect(" + t + ".tag != " +
                   int_const(rt->repr, 0) + ", 0)) cx_panic_unwrap_err(" + location(e->span) + "); " + ok_value(rt, t) + "})";
        }
        return "({ " + ctype(e->lhs->type) + " " + t + " = " + expr(e->lhs) + "; if (__builtin_expect(!" + t +
               (is_niche_opt(e->lhs->type) ? ".v.ptr" : ".has") + ", 0)) cx_panic_unwrap(" + location(e->span) + "); " + t + ".v; })";
    }

    // `a ?? b`: `b` runs only when `a` is `none`. When `b` is an optional too, so is the result.
    std::string coalesce(Expr* e) {
        Type* lt = e->lhs->type;
        bool flat = e->type == lt;
        std::string t = tmp();
        return InOrder() << "({ " << ctype(lt) << " " << t << " = " << expr(e->lhs) << "; " << opt_has(lt, t) << " ? " << t << (flat ? "" : ".v") <<
               " : " << value(e->rhs, e->type) << "; })";
    }

    // `a?.b`: `none`, or the field as an optional. A field that's an optional already isn't wrapped.
    std::string optional_field(Expr* e) {
        Type* lt = e->lhs->type;
        Type* ft = member_type(lt->elem, e->field_index);
        std::string o = ctype(e->type);
        std::string t = tmp();
        std::string field = is_panic_type(lt->elem) && e->field_index == prog_.panic_trace_field
                                ? "(*cx_panic_trace_read(&" + t + ".v.trace, " + t + ".v.raw_trace))"
                                : t + ".v" + member(lt->elem, e->field_index);
        std::string some = ft == e->type ? field : opt_some_init(e->type, o, field);
        return "({ " + ctype(lt) + " " + t + " = " + expr(e->lhs) + "; " + opt_has(lt, t) + " ? " + some + " : (" + o + ")" + zeros(e->type) + "; })";
    }

    // `==` and `!=` on optionals: equal when both are `none`, or both hold equal values.
    std::string optional_equal(Expr* e) {
        bool ne = e->op == Op::ne;
        Expr* other = e->rhs->kind == ExprKind::none_lit ? e->lhs : e->lhs->kind == ExprKind::none_lit ? e->rhs : nullptr;
        if (other) return std::string(ne ? "(" : "(!") + opt_has(other->type, "(" + expr(other) + ")") + ")";
        Type* t = e->lhs->type;
        std::string decls;
        std::vector<std::string> v = sequence({{e->lhs, t}, {e->rhs, t}}, decls);
        std::string a = tmp(), b = tmp();
        std::string eq = equal(t, a, b, true);
        return "({ " + decls + ctype(t) + " " + a + " = " + v[0] + "; " + ctype(t) + " " + b + " = " + v[1] + "; " +
               (ne ? "!(" + eq + ")" : eq) + "; })";
    }

    // An integral type's values: from -neg to pos. `usize` is 32 bits on wasm32 and armv7-linux, and 64 bits elsewhere.
    struct Bounds {
        std::uint64_t neg, pos;
    };
    Bounds bounds(const Type* t) const {
        if (t->kind == TypeKind::char_) return {0, 0xFFFF};
        if (t->kind == TypeKind::rune) return {0, 0x10FFFF};
        if (t->is_usize) return {0, opt_.ptr32 ? 0xFFFFFFFFu : UINT64_MAX};
        if (!t->is_signed && t->bits == 64) return {0, UINT64_MAX};
        if (t->is_signed) return {std::uint64_t{1} << (t->bits - 1), (std::uint64_t{1} << (t->bits - 1)) - 1};
        return {0, (std::uint64_t{1} << t->bits) - 1};
    }

    // `T.try_from(x)`: `x` as a `T` when it's one of T's values, or `none`.
    std::string try_from(Expr* e) {
        Type* ot = e->type;
        Type* to = ot->elem;
        Expr* a = e->args[0].value;
        Type* from = a->type;
        std::string x = tmp();
        std::vector<std::string> tests;
        if (to->kind == TypeKind::enum_) {
            // The tags, as a range when they're consecutive.
            std::vector<std::int64_t> tags;
            bool is_signed = to->repr->is_signed;
            for (const VariantDecl& v : to->item->variants) tags.push_back(static_cast<std::int64_t>(v.tag));
            auto less = [&](std::int64_t p, std::int64_t q) {
                return is_signed ? p < q : static_cast<std::uint64_t>(p) < static_cast<std::uint64_t>(q);
            };
            std::sort(tags.begin(), tags.end(), less);
            bool consecutive = true;
            for (std::size_t i = 1; i < tags.size(); i++) {
                if (static_cast<std::uint64_t>(tags[i]) != static_cast<std::uint64_t>(tags[i - 1]) + 1) consecutive = false;
            }
            auto lo = static_cast<std::uint64_t>(tags.front()), hi = static_cast<std::uint64_t>(tags.back());
            if (consecutive) {
                if (is_signed || lo != 0) tests.push_back(x + " >= " + int_const(from, lo));
                tests.push_back(x + " <= " + int_const(from, hi));
            } else {
                std::string any;
                for (std::size_t i = 0; i < tags.size(); i++) {
                    any += (i ? " || " : "") + x + " == " + int_const(from, static_cast<std::uint64_t>(tags[i]));
                }
                tests.push_back("(" + any + ")");
            }
        } else {
            Bounds f = bounds(from), b = bounds(to);
            if (f.neg > b.neg) tests.push_back(x + " >= " + int_const(from, 0 - b.neg));
            if (f.pos > b.pos) tests.push_back(x + " <= " + int_const(from, b.pos));
            if (to->kind == TypeKind::rune && f.pos >= 0xD800) {
                tests.push_back("(" + x + " < " + int_const(from, 0xD800) + " || " + x + " > " + int_const(from, 0xDFFF) + ")");
            }
        }
        Match m;
        m.tests = tests;
        return "({ " + ctype(from) + " " + x + " = " + expr(a) + "; (" + condition(m) + ") ? (" + ctype(ot) + "){ .v = (" +
               ctype(to) + ")" + x + ", .has = 1 } : (" + ctype(ot) + "){0}; })";
    }

    std::string min_const(const Type* t) { return int_const(t, 0 - bounds(t).neg); }
    std::string max_const(const Type* t) { return int_const(t, bounds(t).pos); }

    // `a.checked_add(b)` and the like: `none` when the result doesn't fit.
    std::string checked(const char* op, const Type* t, const std::string& ot, const std::vector<std::string>& v) {
        std::string r = tmp();
        return "({ " + ctype(t) + " " + r + "; cx_bool " + r + "o = __builtin_" + op + "_overflow(" + v[0] + ", " + v[1] +
               ", &" + r + "); (" + ot + "){ .v = " + r + ", .has = !" + r + "o }; })";
    }

    // `checked_div` is `none` for a zero divisor and for MIN / -1. `checked_rem` is `none` only for
    // a zero divisor, since MIN % -1 is 0, as in Java.
    std::string checked_div(bool rem, const Type* t, const std::string& ot, const std::vector<std::string>& v) {
        std::string a = tmp(), b = tmp(), c = ctype(t);
        std::string head = "({ " + c + " " + a + " = " + v[0] + "; " + c + " " + b + " = " + v[1] + "; ";
        std::string none = "(" + ot + "){0}";
        std::string some = "(" + ot + "){ .v = (" + c + ")(" + a + (rem ? " % " : " / ") + b + "), .has = 1 }";
        if (!t->is_signed) return head + b + " == 0 ? " + none + " : " + some + "; })";
        std::string minus_one = int_const(t, UINT64_MAX);
        if (rem) {
            return head + b + " == 0 ? " + none + " : " + b + " == " + minus_one + " ? (" + ot + "){ .v = 0, .has = 1 } : " +
                   some + "; })";
        }
        return head + "(" + b + " == 0 || (" + a + " == " + min_const(t) + " && " + b + " == " + minus_one + ")) ? " +
               none + " : " + some + "; })";
    }

    // `a.saturating_add(b)` and the like: the nearest value of the type when the result doesn't fit.
    std::string saturating(const char* op, const Type* t, const std::vector<std::string>& v) {
        std::string a = tmp(), b = tmp(), r = tmp(), c = ctype(t);
        std::string head = "({ " + c + " " + a + " = " + v[0] + "; " + c + " " + b + " = " + v[1] + "; " + c + " " + r +
                           "; __builtin_" + op + "_overflow(" + a + ", " + b + ", &" + r + ") ? ";
        std::string sat;
        std::string_view o = op;
        if (!t->is_signed) {
            sat = o == "sub" ? int_const(t, 0) : max_const(t);
        } else if (o == "add") {
            sat = "(" + b + " < 0 ? " + min_const(t) + " : " + max_const(t) + ")";
        } else if (o == "sub") {
            sat = "(" + b + " < 0 ? " + max_const(t) + " : " + min_const(t) + ")";
        } else {
            sat = "((" + a + " < 0) != (" + b + " < 0) ? " + min_const(t) + " : " + max_const(t) + ")";
        }
        return head + sat + " : " + r + "; })";
    }

    std::string array_literal(Expr* e) {
        Type* t = e->type;
        if (e->parts->repeat) {
            Expr* x = e->parts->elems[0];
            if (x->has_bits && x->const_bits == 0) return "((" + ctype(t) + "){0})";
            std::string a = tmp(), v = tmp(), i = tmp();
            return "({ " + ctype(t) + " " + a + "; " + ctype(t->elem) + " " + v + " = " + value(x, t->elem) +
                   "; for (cx_usize " + i + " = 0; " + i + " < " + std::to_string(t->length) + "; " + i + "++) " + a +
                   ".v[" + i + "] = " + v + "; " + a + "; })";
        }
        if (e->parts->elems.empty()) return "((" + ctype(t) + "){0})";
        std::vector<Operand> ops;
        for (Expr* x : e->parts->elems) ops.push_back({x, t->elem});
        std::string decls;
        std::vector<std::string> v = sequence(ops, decls);
        std::string out = "((" + ctype(t) + "){{";
        for (std::size_t i = 0; i < v.size(); i++) out += (i ? ", " : " ") + v[i];
        return wrap(decls, out + " }})");
    }

    std::string block_value(Block* b, Type* t) {
        std::string body = capture([&] {
            indent_++;
            stmts(b, true);
            if (b->tail && b->drops.empty()) {
                line(value(b->tail, t) + ";");
            } else if (b->tail) {
                std::string r = tmp();
                line(ctype(t) + " " + r + " = " + value(b->tail, t) + ";");
                drops(b->drops);
                line(r + ";");
            } else {
                drops(b->drops);
            }
            indent_--;
        });
        return "({\n" + body + std::string(static_cast<std::size_t>(indent_) * 4, ' ') + "})";
    }

    std::string if_value(Expr* e) {
        Type* t = e->type;
        // A simple `if c { a } else { b }` is C's `?:`.
        Expr* el = e->parts->else_;
        if (!e->parts->let_pattern && e->block->stmts.empty() && e->block->tail && el->kind == ExprKind::block && el->block->stmts.empty() &&
            el->block->tail && e->block->tail->type->kind != TypeKind::never &&
            el->block->tail->type->kind != TypeKind::never) {
            return InOrder() << "(" << condition_expr(e->cond) << " ? " << value(e->block->tail, t) << " : " << value(el->block->tail, t) << ")";
        }
        std::string r = tmp();
        std::string body = capture([&] {
            indent_++;
            line(ctype(t) + " " + r + ";");
            branch_chain(e, t, r);
            line(r + ";");
            indent_--;
        });
        return "({\n" + body + std::string(static_cast<std::size_t>(indent_) * 4, ' ') + "})";
    }

    void branch_chain(Expr* e, Type* t, const std::string& r) {
        if (e->parts->let_pattern) {
            line("{");
            indent_++;
            std::string at, unwrap_base;
            Match m = let_match(e, at, unwrap_base);
            line("if (" + condition(m) + ") {");
            indent_++;
            bool dead_after = e->let_consumes && consumed_local_dead_after(e->cond, e->parts->hidden, at, unwrap_base);
            const Local* consumed = consumed_root_local(e->cond, e->parts->hidden);
            bool exact_zero = handle_inside(e->cond);
            bind(m, true, false, e->by_mut && handle_inside(e->cond), dead_after, at, e->parts->let_pattern->type, consumed,
                 e->parts->let_pattern, e->parts->hidden && e->let_consumes, exact_zero, unwrap_base);
            if (e->let_consumes)
                take_apart(m, at, e->parts->let_pattern->type, e->parts->let_pattern, exact_zero, unwrap_base, dead_after,
                           !unwrap_base.empty() && is_single_ptr_box(e->parts->let_pattern->type));
            indent_--;
            branch_body(e->block, t, r);
            indent_++;
            drops(e->parts->let_drops);
            indent_--;
            line("} else {");
            if (e->parts->else_->kind == ExprKind::if_) {
                indent_++;
                branch_chain(e->parts->else_, t, r);
                indent_--;
            } else {
                branch_body(e->parts->else_->block, t, r);
            }
            line("}");
            if (e->parts->hidden && e->drop_hidden) line(drop_fn(e->parts->hidden->type) + "(&" + local_name(e->parts->hidden) + ");");
            indent_--;
            line("}");
            return;
        }
        line("if (" + condition_expr(e->cond) + ") {");
        branch_body(e->block, t, r);
        Expr* el = e->parts->else_;
        if (el->kind == ExprKind::if_) {
            line("} else {");
            indent_++;
            branch_chain(el, t, r);
            indent_--;
            line("}");
            return;
        }
        line("} else {");
        branch_body(el->block, t, r);
        line("}");
    }

    // Whether each branch of `if c { a } else { b }`, or of a `match`, writes a `t` straight where it
    // goes: a large one in a release build, as for `made_in_place`.
    bool branches_in_place(const Expr* e, const Type* t) const {
        return opt_.release && e->type == t && !e->parts->to_dyn && !e->own_view && approx_bytes(t) > 64 &&
               (e->kind == ExprKind::match || (e->kind == ExprKind::if_ && e->parts->else_));
    }

    // A block whose value is a local of its own, as `{ var a = make(); a.n = 5; a }` in an `if`: that
    // local, when it can be made where the block's value goes, rather than copied there at the end.
    // Clang does it for what it keeps in registers, so this is for a value larger than that, in a
    // release build, as a debugger shows locals by their names.
    const Local* made_in_place(const Block* b, const Type* t) const {
        const Expr* e = b->tail;
        if (!opt_.release || !e || e->kind != ExprKind::name || !e->local || e->type != t || e->parts->to_dyn || e->own_view) return nullptr;
        const Local* l = e->local;
        if ((!e->moves && !is_copy(t)) || approx_bytes(t) <= 64 || l->type != t || !l->owns || l->clear_on_move || l->is_param ||
            l->is_loop_var || l->is_view || l->is_part_view || l->stack_parts || l->kept_in || captured_local(l)) {
            return nullptr;
        }
        for (const Stmt* s : b->stmts) {
            if (s->kind != StmtKind::let || s->local != l) continue;
            bool plain = !s->else_ && !s->else_block && s->pattern->kind == PatternKind::binding && !is_uninit_call(s->value);
            return plain && s->value->type->kind != TypeKind::never ? l : nullptr;
        }
        return nullptr;
    }

    void branch_body(Block* b, Type* t, const std::string& r) {
        indent_++;
        const Local* placed = made_in_place(b, t);
        if (placed) {
            aliases_[placed] = r;
            placed_.insert(placed);
        }
        stmts(b, true);
        if (b->tail && !placed) {
            if (b->tail->type->kind == TypeKind::never) expr_stmt(b->tail);
            else line(r + " = " + value(b->tail, t) + ";");
        }
        drops(b->drops);
        indent_--;
    }

    std::string loop_value(Expr* e) {
        std::string id = std::to_string(e->parts->loop_id);
        Type* t = e->type;
        std::string body = capture([&] {
            indent_++;
            if (t->kind != TypeKind::never && t->kind != TypeKind::unit) line(ctype(t) + " cx_lv" + id + ";");
            start_keeps(e->block->keeps);
            line("for (;;) {");
            indent_++;
            loop_frames_[e->parts->loop_id] = frames_.size();
            in_loop(e->span, [&] { stmts(e->block, false); });
            line("cx_cont" + id + ":;");
            fuel_tick();
            indent_--;
            line("}");
            line("cx_brk" + id + ":;");
            end_keeps(e->block->keeps);
            if (t->kind != TypeKind::never && t->kind != TypeKind::unit) line("cx_lv" + id + ";");
            indent_--;
        });
        return "({\n" + body + std::string(static_cast<std::size_t>(indent_) * 4, ' ') + "})";
    }

    std::string conversion(Expr* e) {
        Type* to = e->type;
        Expr* a = e->args[0].value;
        Type* from = a->type;
        if (to->kind == TypeKind::string) {
            // A literal costs nothing; any other `str` is copied, since it could be a view of
            // memory something else owns.
            if (a->kind == ExprKind::string_lit && a->parts->interpolations.empty()) {
                return "cx_string_lit(" + c_string_literal(literal_text(a)) + ", " + std::to_string(literal_text(a).size()) + ")";
            }
            return "cx_string_from(" + expr(a) + ")";
        }
        std::string x = expr(a);
        switch (e->conv) {
            case Conv::exact: return "((" + ctype(to) + ")" + x + ")";
            case Conv::nearest:
                // A constant initializer needs a C constant expression.
                if (!e->is_const && to->bits == 32 && from->kind == TypeKind::int_ && from->bits == 64)
                    return std::string(from->is_signed ? "cx_i64_to_f32(" : "cx_u64_to_f32(") + x + ")";
                return "((" + ctype(to) + ")" + x + ")";
            case Conv::wrap:
                // Through the unsigned type of the target's width, so the low bits are kept.
                if (to->is_signed) return "((" + ctype(to) + ")(" + unsigned_of(to) + ")" + x + ")";
                return "((" + ctype(to) + ")" + x + ")";
            case Conv::saturate: return "cx_" + helper(from) + "_to_" + helper(to) + "(" + x + ")";
            case Conv::round: return "cx_round_" + helper(from) + "(" + x + ")";
            case Conv::none: break;
        }
        return x;
    }

    std::string prim_method(Expr* e) {
        Expr* recv = e->callee->lhs;
        Type* t = recv->type;
        std::vector<Operand> ops{{recv, t}};
        bool rotate = e->prim == PrimMethod::rotate_left || e->prim == PrimMethod::rotate_right;
        for (const Arg& a : e->args) ops.push_back({a.value, rotate ? a.value->type : t});
        std::string decls;
        std::vector<std::string> v = sequence(ops, decls);
        std::string h = helper(t);
        std::string r;
        switch (e->prim) {
            case PrimMethod::abs: r = "cx_abs_" + h + "(" + v[0] + ")"; break;
            case PrimMethod::min: r = "cx_min_" + h + "(" + v[0] + ", " + v[1] + ")"; break;
            case PrimMethod::max: r = "cx_max_" + h + "(" + v[0] + ", " + v[1] + ")"; break;
            case PrimMethod::is_nan: r = "(" + v[0] + " != " + v[0] + ")"; break;
            case PrimMethod::is_finite: r = "(cx_bool)__builtin_isfinite(" + v[0] + ")"; break;
            case PrimMethod::is_infinite: r = "(cx_bool)__builtin_isinf(" + v[0] + ")"; break;
            case PrimMethod::total_cmp:
                r = "((" + ctype(e->type) + ")(cx_total_cmp_" + h + "(" + v[0] + ", " + v[1] + ") + 1))";
                break;
            case PrimMethod::sqrt: r = std::string(t->bits == 32 ? "__builtin_sqrtf(" : "__builtin_sqrt(") + v[0] + ")"; break;
            case PrimMethod::floor: r = std::string(t->bits == 32 ? "__builtin_floorf(" : "__builtin_floor(") + v[0] + ")"; break;
            case PrimMethod::ceil: r = std::string(t->bits == 32 ? "__builtin_ceilf(" : "__builtin_ceil(") + v[0] + ")"; break;
            case PrimMethod::rint: r = std::string(t->bits == 32 ? "__builtin_rintf(" : "__builtin_rint(") + v[0] + ")"; break;
            case PrimMethod::mul_add:
                r = std::string(t->bits == 32 ? "__builtin_fmaf(" : "__builtin_fma(") + v[0] + ", " + v[1] + ", " + v[2] + ")";
                break;
            case PrimMethod::wrapping_add: r = operate(Op::add, t, t, v[0], v[1], e->args[0].value, e->span); break;
            case PrimMethod::wrapping_sub: r = operate(Op::sub, t, t, v[0], v[1], e->args[0].value, e->span); break;
            case PrimMethod::wrapping_mul: r = operate(Op::mul, t, t, v[0], v[1], e->args[0].value, e->span); break;
            case PrimMethod::floor_div: r = "cx_floor_div_" + h + "(" + v[0] + ", " + v[1] + ", " + location(e->span) + ")"; break;
            case PrimMethod::floor_mod: r = "cx_floor_mod_" + h + "(" + v[0] + ", " + v[1] + ", " + location(e->span) + ")"; break;
            case PrimMethod::checked_add: r = checked("add", t, ctype(e->type), v); break;
            case PrimMethod::checked_sub: r = checked("sub", t, ctype(e->type), v); break;
            case PrimMethod::checked_mul: r = checked("mul", t, ctype(e->type), v); break;
            case PrimMethod::widening_mul: {
                // One multiply twice as wide, then its halves.
                std::string wide = t->bits == 64 ? "unsigned __int128" : "cx_u" + std::to_string(t->bits * 2), p = tmp();
                std::string c = ctype(t);
                r = "({ " + wide + " " + p + " = (" + wide + ")" + v[0] + " * " + v[1] + "; ((" + ctype(e->type) + "){ (" + c + ")" + p +
                    ", (" + c + ")(" + p + " >> " + std::to_string(t->bits) + ") }); })";
                break;
            }
            case PrimMethod::checked_div: r = checked_div(false, t, ctype(e->type), v); break;
            case PrimMethod::checked_rem: r = checked_div(true, t, ctype(e->type), v); break;
            case PrimMethod::saturating_add: r = saturating("add", t, v); break;
            case PrimMethod::saturating_sub: r = saturating("sub", t, v); break;
            case PrimMethod::saturating_mul: r = saturating("mul", t, v); break;
            case PrimMethod::to_bits:
                r = t->bits == 32 ? "((union { cx_f32 f; cx_u32 u; }){ .f = " + v[0] + " }).u"
                                  : "((union { cx_f64 f; cx_u64 u; }){ .f = " + v[0] + " }).u";
                break;
            case PrimMethod::rotate_left:
            case PrimMethod::rotate_right: {
                // Java's rotations, which take the count modulo the width.
                std::string bits = std::to_string(bits_of(t));
                std::string fn = std::string(e->prim == PrimMethod::rotate_left ? "__builtin_rotateleft" : "__builtin_rotateright") + bits;
                r = "((" + ctype(t) + ")" + fn + "((" + unsigned_of(t) + ")" + v[0] + ", (cx_u32)" + v[1] + "))";
                break;
            }
            case PrimMethod::trailing_zeros:
            case PrimMethod::leading_zeros:
            case PrimMethod::count_ones: {
                // In the receiver's width, as Java counts them: 0 has as many zeros as the type
                // has bits, which clang makes one tzcnt or lzcnt where the target has it.
                int bits = bits_of(t);
                std::string u = "((" + std::string(bits == 64 ? "cx_u64" : "cx_u32") + ")(" + unsigned_of(t) + ")" + v[0] + ")";
                std::string w = std::to_string(bits), z = tmp();
                if (e->prim == PrimMethod::count_ones) {
                    r = "((cx_i32)" + std::string(bits == 64 ? "__builtin_popcountll(" : "__builtin_popcount(") + u + "))";
                } else if (e->prim == PrimMethod::trailing_zeros) {
                    if (bits < 32) r = "((cx_i32)__builtin_ctz(" + u + " | " + std::to_string(1u << bits) + "u))";
                    else r = "({ " + std::string(bits == 64 ? "cx_u64" : "cx_u32") + " " + z + " = " + u + "; (cx_i32)(" + z + " ? " + (bits == 64 ? "__builtin_ctzll" : "__builtin_ctz") + "(" + z + ") : " + w + "); })";
                } else {
                    if (bits < 32) r = "((cx_i32)__builtin_clz((" + u + " << " + std::to_string(32 - bits) + ") | " + std::to_string(1u << (31 - bits)) + "u))";
                    else r = "({ " + std::string(bits == 64 ? "cx_u64" : "cx_u32") + " " + z + " = " + u + "; (cx_i32)(" + z + " ? " + (bits == 64 ? "__builtin_clzll" : "__builtin_clz") + "(" + z + ") : " + w + "); })";
                }
                break;
            }
            default: r = "0"; break;
        }
        return wrap(decls, r);
    }

    // `T.parse(text)`, `f64.from_bits(b)` and `String.from_utf8(bytes)`.
    std::string prim_static(Expr* e) {
        Type* t = e->named_type;
        Expr* a = e->args[0].value;
        std::string o = ctype(e->type), v = tmp(), r = tmp();
        if (e->prim == PrimMethod::div_wide) {
            // The checks first, then one division twice as wide as the type.
            std::string c = ctype(t), h = tmp(), l = tmp(), d = tmp(), q = tmp(), at = location(e->span);
            std::string s = InOrder() << "({ " << c << " " << h << " = " << value(e->args[0].value, t) << "; " << c << " " << l << " = " <<
                            value(e->args[1].value, t) << "; " << c << " " << d << " = " << value(e->args[2].value, t) << "; ";
            s += "if (__builtin_expect(" + d + " == 0, 0)) cx_panic_div_zero(" + at + "); ";
            s += "if (__builtin_expect(" + h + " >= " + d + ", 0)) cx_panic_text(" + at +
                 ", \"the quotient doesn't fit, since the high half isn't less than what it's divided by\"); ";
            if (t->bits == 64) {
                s += "cx_u64 " + r + "; cx_u64 " + q + " = cx_div_wide_u64(" + h + ", " + l + ", " + d + ", &" + r + "); ";
            } else {
                std::string n = tmp();
                s += "cx_u64 " + n + " = ((cx_u64)" + h + " << " + std::to_string(t->bits) + ") | " + l + "; " + c + " " + q +
                     " = (" + c + ")(" + n + " / " + d + "); " + c + " " + r + " = (" + c + ")(" + n + " % " + d + "); ";
            }
            return s + "(" + o + "){ (" + c + ")" + q + ", (" + c + ")" + r + " }; })";
        }
        if (e->prim == PrimMethod::parse_radix) {
            // The text, then the base, which is checked before the text is read, as Java's
            // `parseInt` does.
            Expr* base = e->args[1].value;
            std::string decls, b = tmp();
            std::vector<std::string> ops = sequence({{a, a->type, Pass::text}, {base, base->type}}, decls);
            std::string text = ops[0], s = "({ " + decls;
            if (effects(a) && !effects(base) && !base->has_bits) {
                std::string x = tmp();
                s += "cx_str " + x + " = " + text + "; ";
                text = x;
            }
            s += "cx_u32 " + b + " = " + ops[1] + "; if (__builtin_expect(" + b + " - 2 > 34, 0)) cx_panic_radix(" + b + ", " +
                 location(e->span) + "); ";
            if (t->is_signed) {
                std::string lo = t->bits == 64 ? "(-9223372036854775807LL - 1)" : "(-" + std::to_string(1ull << (t->bits - 1)) + "LL)";
                std::string hi = std::to_string((1ull << (t->bits - 1)) - 1) + "LL";
                return s + "cx_i64 " + v + "; cx_bool " + r + " = cx_parse_i64_radix(" + text + ", " + b + ", " + lo + ", " + hi + ", &" +
                       v + "); (" + o + "){ .v = (" + ctype(t) + ")" + v + ", .has = " + r + " }; })";
            }
            std::string hi = t->is_usize ? "(cx_u64)(cx_usize)-1"
                             : t->bits == 64 ? "18446744073709551615ULL"
                                             : std::to_string((1ull << t->bits) - 1) + "ULL";
            return s + "cx_u64 " + v + "; cx_bool " + r + " = cx_parse_u64_radix(" + text + ", " + b + ", " + hi + ", &" + v + "); (" + o +
                   "){ .v = (" + ctype(t) + ")" + v + ", .has = " + r + " }; })";
        }
        switch (e->prim) {
            case PrimMethod::parse: {
                std::string text = text_view(a);
                std::string call;
                if (is_float(t)) {
                    call = std::string(t->bits == 32 ? "cx_parse_f32(" : "cx_parse_f64(") + text + ", &" + v + ")";
                    return "({ " + ctype(t) + " " + v + "; cx_bool " + r + " = " + call + "; (" + o + "){ .v = " + v +
                           ", .has = " + r + " }; })";
                }
                if (t->is_signed) {
                    std::string lo = t->bits == 64 ? "(-9223372036854775807LL - 1)"
                                                   : "(-" + std::to_string(1ull << (t->bits - 1)) + "LL)";
                    std::string hi = std::to_string((1ull << (t->bits - 1)) - 1) + "LL";
                    call = "cx_parse_i64(" + text + ", " + lo + ", " + hi + ", &" + v + ")";
                    return "({ cx_i64 " + v + "; cx_bool " + r + " = " + call + "; (" + o + "){ .v = (" + ctype(t) + ")" + v +
                           ", .has = " + r + " }; })";
                }
                std::string hi = t->is_usize ? "(cx_u64)(cx_usize)-1"
                                 : t->bits == 64 ? "18446744073709551615ULL"
                                                 : std::to_string((1ull << t->bits) - 1) + "ULL";
                call = "cx_parse_u64(" + text + ", " + hi + ", &" + v + ")";
                return "({ cx_u64 " + v + "; cx_bool " + r + " = " + call + "; (" + o + "){ .v = (" + ctype(t) + ")" + v +
                       ", .has = " + r + " }; })";
            }
            case PrimMethod::from_bits:
                return t->bits == 32 ? "((union { cx_u32 u; cx_f32 f; }){ .u = " + value(a, a->type) + " }).f"
                                     : "((union { cx_u64 u; cx_f64 f; }){ .u = " + value(a, a->type) + " }).f";
            case PrimMethod::from_utf8:
                // The string takes the list's memory, which has the same layout.
                return "({ " + ctype(a->type) + " " + v + " = " + value(a, a->type) + "; " + o + " " + r + " = " + zeros(e->type) + "; if (cx_utf8_valid(" +
                       v + ".ptr, " + v + ".len)) { " + r + ".v.ptr = " + v + ".ptr; " + r + ".v.len = " + v + ".len; " + r +
                       ".v.cap = " + v + ".cap; " + r + ".has = 1; } else { cx_free(" + v + ".ptr, " + v + ".cap); } " + r + "; })";
            default: return "0";
        }
    }

    // The runtime calls that print a string literal's parts, or a `str` value.
    // As in Java, where the string is built before it's printed, the values in braces are worked
    // out first, left to right, into `decls`, and only then is anything printed.
    void print_parts(Expr* m, std::string& decls, std::string& out) {
        if (m->kind != ExprKind::string_lit) {
            out += (is_part(m) ? "cx_print_str(" + text_view(m) + ");" : show_value(m->type, expr(m))) + " ";
            return;
        }
        std::vector<Operand> ops;
        for (Expr* x : m->parts->interpolations) {
            Pass pass = is_part(x) ? Pass::text : !is_copy(x->type) ? Pass::address : Pass::value;
            ops.push_back({x, x->type, pass});
        }
        std::vector<std::string> values = sequence(ops, decls);
        // `sequence` leaves only the last operand with an effect in place; it runs first too.
        for (std::size_t i = ops.size(); i-- > 0;) {
            if (!effects(ops[i].e)) continue;
            std::string t = tmp();
            std::string ct = ops[i].pass == Pass::text    ? std::string("cx_str")
                           : ops[i].pass == Pass::address ? "const " + ctype(ops[i].want) + "*"
                                                          : ctype(ops[i].want);
            decls += ct + " " + t + " = " + values[i] + "; ";
            values[i] = t;
            break;
        }
        std::size_t next = 0;
        for (const StringPart& p : m->literal->parts) {
            if (!p.is_expr) {
                if (!p.text.empty()) out += "cx_print_str(" + str_const(p.text) + "); ";
                continue;
            }
            std::size_t idx = next;
            Expr* x = m->parts->interpolations[next];
            std::string v = values[next++];
            if (ops[idx].pass == Pass::address) v = "(*" + v + ")";
            if (p.spec.present) out += format_value(x->type, v, p.spec, is_part(x)) + " ";
            else out += (is_part(x) ? "cx_print_str(" + v + ");" : show_value(x->type, v)) + " ";
        }
    }

    // `{x:spec}`: the call that writes the value `v` of type `t` as the format says (CLX-93), or
    // with `part`, the text `v`, a `cx_str`. Numbers, text, `bool`s, runes and plain enums go
    // straight to the runtime. Anything else is shown into a string first, which is padded.
    std::string format_value(const Type* t, const std::string& v, const FormatSpec& f, bool part) {
        int flags = (f.plus ? 1 : 0) | (f.alt ? 2 : 0) | (f.zero ? 4 : 0) | (f.group == ',' ? 8 : 0) | (f.group == '_' ? 16 : 0);
        std::string spec = "((cx_spec){" + std::to_string(f.fill) + "u, " + std::to_string(f.width) + "u, " + std::to_string(f.precision) +
                           ", " + std::to_string(static_cast<unsigned char>(f.align)) + ", " + std::to_string(flags) + ", " +
                           std::to_string(static_cast<unsigned char>(f.kind)) + "})";
        if (part) return "cx_format_str(" + v + ", " + spec + ");";
        if (!hand(t, prop_display)) {
            if (is_int(t)) {
                if (f.kind == 'x' || f.kind == 'X' || f.kind == 'o' || f.kind == 'b') {
                    return "cx_format_u64((cx_u64)(" + std::string(unsigned_of(t)) + ")(" + v + "), " + spec + ");";
                }
                return t->is_signed ? "cx_format_i64((cx_i64)(" + v + "), " + spec + ");" : "cx_format_u64((cx_u64)(" + v + "), " + spec + ");";
            }
            if (is_float(t)) return std::string(t->bits == 32 ? "cx_format_f32(" : "cx_format_f64(") + v + ", " + spec + ");";
            switch (t->kind) {
                case TypeKind::str: return "cx_format_str(" + v + ", " + spec + ");";
                case TypeKind::string: return "cx_format_str(cx_sv(" + v + "), " + spec + ");";
                case TypeKind::bool_: return "cx_format_str((" + v + ") ? " + str_const("true") + " : " + str_const("false") + ", " + spec + ");";
                case TypeKind::rune: return "cx_format_rune(" + v + ", " + spec + ");";
                case TypeKind::char_: {
                    std::string c = tmp();
                    return "{ cx_char " + c + " = " + v + "; cx_format_rune(" + c + " >= 0xD800 && " + c + " <= 0xDFFF ? 0xFFFD : " + c + ", " +
                           spec + "); }";
                }
                case TypeKind::enum_:
                    if (!t->has_data) return "cx_format_str(" + enum_name_fn(t) + "(" + v + "), " + spec + ");";
                    break;
                default: break;
            }
        }
        std::string b = tmp(), prev = tmp();
        return "{ cx_String " + b + " = {0}; cx_String* " + prev + " = cx_fmt_begin(&" + b + "); " + show_value(t, v) + " cx_fmt_end(" + prev +
               "); cx_format_str(cx_sv(" + b + "), " + spec + "); cx_drop_String(&" + b + "); }";
    }

    // A string literal with `{...}` parts, as a `String`: the values are worked out, then printed
    // into the string.
    std::string string_value(Expr* e) {
        std::string decls, out, s = tmp();
        if (direct_string_parts(e, "&" + s, decls, out, true)) {
            return "({ " + decls + "cx_String " + s + " = {0}; " + out + s + "; })";
        }
        print_parts(e, decls, out);
        std::string prev = tmp();
        return "({ " + decls + "cx_String " + s + " = {0}; cx_String* " + prev + " = cx_fmt_begin(&" + s + "); " + out +
               "cx_fmt_end(" + prev + "); " + s + "; })";
    }

    // Fast path for plain interpolated strings containing only literal text, str/String,
    // integers (no custom Display), runes and bools with no format specs. Bypasses TLS `fmt_to` and
    // pre-sizes the destination String in a single allocation.
    bool direct_string_parts(Expr* m, const std::string& target, std::string& decls, std::string& out, bool fresh) {
        if (!m || m->kind != ExprKind::string_lit) return false;
        std::size_t next = 0;
        for (const StringPart& p : m->literal->parts) {
            if (!p.is_expr) continue;
            if (p.spec.present) return false;
            Expr* x = m->parts->interpolations[next++];
            const Type* t = x->type;
            if (hand(t, prop_display)) return false;
            bool ok = is_part(x) || t->kind == TypeKind::str || t->kind == TypeKind::string ||
                      t->kind == TypeKind::bool_ || t->kind == TypeKind::rune || is_int(t);
            if (!ok) return false;
        }
        std::vector<Operand> ops;
        for (Expr* x : m->parts->interpolations) {
            bool as_text = is_part(x) || x->type->kind == TypeKind::str || x->type->kind == TypeKind::string;
            ops.push_back({x, x->type, as_text ? Pass::text : Pass::value});
        }
        std::vector<std::string> values = sequence(ops, decls);
        for (std::size_t i = ops.size(); i-- > 0;) {
            if (!effects(ops[i].e)) continue;
            std::string t = tmp();
            decls += (ops[i].pass == Pass::text ? std::string("cx_str") : ctype(ops[i].want)) + " " + t + " = " + values[i] + "; ";
            values[i] = t;
            break;
        }
        // Hoist text and non-name bool and rune operands so each is evaluated exactly once when computing
        // the exact length and copying bytes.
        if (fresh) {
            for (std::size_t i = 0; i < ops.size(); i++) {
                const Type* t = ops[i].e->type;
                if ((ops[i].pass == Pass::text && !(ops[i].e->kind == ExprKind::name && t->kind == TypeKind::str)) ||
                    ((t->kind == TypeKind::bool_ || t->kind == TypeKind::rune) && ops[i].e->kind != ExprKind::name)) {
                    std::string tn = tmp();
                    std::string ct = ops[i].pass == Pass::text ? "cx_str" : ctype(t);
                    decls += ct + " " + tn + " = " + values[i] + "; ";
                    values[i] = tn;
                }
            }
        }
        // Pre-format integers into stack buffers on fresh strings so we allocate the exact final
        // byte length (no over-allocation into larger allocator size classes, and no realloc).
        std::vector<std::string> fmt_buf(ops.size());
        std::vector<std::string> fmt_len(ops.size());
        std::size_t const_cap = 0;
        std::string dyn_cap;
        auto add_dyn = [&](const std::string& expr_len) {
            dyn_cap += (dyn_cap.empty() ? "" : " + ") + expr_len;
        };
        next = 0;
        for (const StringPart& p : m->literal->parts) {
            if (!p.is_expr) {
                const_cap += p.text.size();
                continue;
            }
            std::size_t idx = next;
            Expr* x = m->parts->interpolations[next];
            const std::string& v = values[next++];
            const Type* t = x->type;
            if (ops[idx].pass == Pass::text) {
                if (fresh) add_dyn(v + ".len");
            } else if (t->kind == TypeKind::bool_) {
                if (fresh) add_dyn("((cx_usize)((" + v + ") ? 4 : 5))");
                else const_cap += 5;
            } else if (t->kind == TypeKind::rune) {
                if (fresh) add_dyn("(cx_usize)(1 + (" + v + " >= 0x80) + (" + v + " >= 0x800) + (" + v + " >= 0x10000))");
                else const_cap += 4;
            } else if (is_int(t)) {
                if (fresh) {
                    std::string b = tmp(), n = tmp(), vv = tmp();
                    fmt_buf[idx] = b;
                    fmt_len[idx] = n;
                    if (t->is_signed) {
                        decls += "char " + b + "[24]; cx_i64 " + vv + " = (cx_i64)(" + v + "); int " + n +
                                 " = cx_u64_text(" + vv + " < 0 ? (cx_u64)0 - (cx_u64)" + vv + " : (cx_u64)" + vv +
                                 ", " + b + " + 24); if (" + vv + " < 0) " + b + "[24 - ++" + n + "] = '-'; ";
                    } else {
                        decls += "char " + b + "[24]; int " + n + " = cx_u64_text((cx_u64)(" + v + "), " + b + " + 24); ";
                    }
                    add_dyn("(cx_usize)" + n);
                } else {
                    int bits = t->is_usize ? 64 : t->bits;
                    const_cap += (bits <= 8 ? 4 : bits <= 16 ? 6 : bits <= 32 ? 11 : 20);
                }
            }
        }
        if (fresh) {
            std::string cap_e = dyn_cap.empty() ? std::to_string(const_cap)
                                                : (const_cap ? std::to_string(const_cap) + " + " + dyn_cap : dyn_cap);
            if (cap_e != "0") out += "cx_string_prealloc(" + target + ", (cx_usize)(" + cap_e + ")); ";
        } else if (dyn_cap.empty() && const_cap > 0) {
            out += "cx_string_reserve(" + target + ", (cx_usize)" + std::to_string(const_cap) + "); ";
        }
        next = 0;
        for (const StringPart& p : m->literal->parts) {
            if (!p.is_expr) {
                if (!p.text.empty()) {
                    out += "cx_string_push_bytes(" + target + ", (const cx_u8*)" + c_string_literal(p.text) + ", " +
                           std::to_string(p.text.size()) + "); ";
                }
                continue;
            }
            std::size_t idx = next;
            Expr* x = m->parts->interpolations[next];
            const std::string& v = values[next++];
            const Type* t = x->type;
            if (ops[idx].pass == Pass::text) {
                out += "cx_string_push_str(" + target + ", " + v + "); ";
            } else if (t->kind == TypeKind::bool_) {
                out += "cx_string_push_bool(" + target + ", " + v + "); ";
            } else if (t->kind == TypeKind::rune) {
                out += "cx_string_push_rune(" + target + ", " + v + "); ";
            } else if (is_int(t)) {
                if (fresh) {
                    out += "cx_string_push_bytes(" + target + ", (const cx_u8*)(" + fmt_buf[idx] + " + 24 - " + fmt_len[idx] + "), (cx_usize)" + fmt_len[idx] + "); ";
                } else {
                    if (t->is_signed) out += "cx_string_push_i64(" + target + ", (cx_i64)(" + v + ")); ";
                    else out += "cx_string_push_u64(" + target + ", (cx_u64)(" + v + ")); ";
                }
            }
        }
        return true;
    }

    // `[a, b]` and `[x; n]` as a list. The elements are worked out in order, straight into the
    // memory the list owns.
    // Returns a C compile-time constant initializer for `e` of exact type `want`, or false if `e`
    // needs runtime evaluation. Used to lower large constant list literals to `static const` + memcpy.
    bool const_list_elem(Expr* e, Type* want, std::string& out) {
        if (!e || !want || e->type != want) return false;
        if (e->has_bits) {
            out = is_float(want) ? float_const(want, e->const_bits) : int_const(want, e->const_bits);
            return true;
        }
        switch (e->kind) {
            case ExprKind::string_lit: {
                if (!e->parts->interpolations.empty()) return false;
                std::string txt = literal_text(e);
                if (want->kind == TypeKind::string) {
                    out = "{(cx_u8*)" + c_string_literal(txt) + ", " + std::to_string(txt.size()) + ", 0}";
                    return true;
                }
                if (want->kind == TypeKind::str) {
                    out = "{(const cx_u8*)" + c_string_literal(txt) + ", " + std::to_string(txt.size()) + "}";
                    return true;
                }
                return false;
            }
            case ExprKind::none_lit:
                if (uses_) uses_->add_type(want);
                out = zeros(want);
                return true;
            case ExprKind::call: {
                if (e->call != CallKind::some || want->kind != TypeKind::optional || e->args.size() != 1) return false;
                std::string inner;
                if (!const_list_elem(e->args[0].value, want->elem, inner)) return false;
                if (uses_) uses_->add_type(want);
                out = "{ .v = " + inner + ", .has = 1 }";
                return true;
            }
            case ExprKind::tuple: {
                if (want->kind != TypeKind::tuple || e->parts->elems.size() != want->elems.size() || e->parts->elems.empty()) return false;
                std::string s = "{";
                for (std::size_t i = 0; i < e->parts->elems.size(); i++) {
                    std::string el;
                    if (!const_list_elem(e->parts->elems[i], want->elems[i], el)) return false;
                    if (i) s += ", ";
                    s += ".f" + std::to_string(i) + " = " + el;
                }
                out = s + "}";
                return true;
            }
            case ExprKind::array_lit: {
                if (want->kind != TypeKind::array || e->parts->repeat || e->parts->elems.size() != want->length) return false;
                std::string s = "{{";
                for (std::size_t i = 0; i < e->parts->elems.size(); i++) {
                    std::string el;
                    if (!const_list_elem(e->parts->elems[i], want->elem, el)) return false;
                    if (i) s += ", ";
                    s += el;
                }
                out = s + "}}";
                return true;
            }
            case ExprKind::struct_lit: {
                if (e->ref == Ref::variant || want->kind != TypeKind::struct_ || !want->item || want->item->c_union) return false;
                Item* st = want->item;
                if (e->parts->elems.size() != st->fields.size()) return false;
                std::string s = "{";
                for (std::size_t i = 0; i < st->fields.size(); i++) {
                    Expr* fv = e->parts->elems[i] ? e->parts->elems[i] : st->fields[i].default_value;
                    std::string el;
                    if (!const_list_elem(fv, st->fields[i].resolved, el)) return false;
                    if (i) s += ", ";
                    s += "." + ident(st->fields[i].name) + " = " + el;
                }
                if (uses_) uses_->add_type(want);
                out = s + "}";
                return true;
            }
            default:
                return false;
        }
    }

    std::string list_literal(Expr* e) {
        Type* t = e->type;
        std::string l = ctype(t), el = ctype(t->elem);
        if (e->parts->repeat) {
            std::string v = tmp(), n = tmp(), r = tmp(), i = tmp();
            return InOrder() << "({ " << el << " " << v << " = " << value(e->parts->elems[0], t->elem) << "; cx_usize " << n << " = " <<
                   value(e->parts->repeat, e->parts->repeat->type) << "; " << l << " " << r << " = {0}; if (" << n << ") { " << r << ".ptr = (" << el <<
                   "*)cx_grow(0, &" << r << ".cap, 0, " << n << ", sizeof(" << el << ")); for (cx_usize " << i << " = 0; " << i << " < " <<
                   n << "; " << i << "++) " << r << ".ptr[" << i << "] = " << v << "; " << r << ".len = " << n << "; } " << r << "; })";
        }
        if (e->parts->elems.empty()) return "((" + l + "){0})";
        if (t->shared) {
            std::string b = tmp(), p = tmp(), first;
            std::string sh = shared_head(t->elem), v = value_before_block(e->parts->elems[0], t->elem, first);
            return "({ " + first + "char* " + b + " = (char*)cx_alloc(" + sh + " + sizeof(" + el + ")); *(cx_usize*)" + b + " = 1; " + el +
                   "* " + p + " = (" + el + "*)(" + b + " + " + sh + "); " + p + "[0] = " + v + "; (" + l + "){ " + p + " }; })";
        }
        if (t->boxed) {
            std::string p = tmp(), first;
            std::string v = value_before_block(e->parts->elems[0], t->elem, first);
            return "({ " + first + el + "* " + p + " = (" + el + "*)cx_alloc(sizeof(" + el + ")); " + p + "[0] = " + v + "; (" + l +
                   "){ " + p + " }; })";
        }
        // One nothing keeps, whose elements are on the stack or in a table (see `on_stack`).
        bool stays = on_stack(e) && !frames_.empty();
        if (stays && plain_constants(e)) {
            std::string arr = tmp(), n = std::to_string(e->parts->elems.size()), items;
            for (std::size_t k = 0; k < e->parts->elems.size(); k++) {
                std::string cv;
                const_list_elem(e->parts->elems[k], t->elem, cv);
                items += (k == 0 ? "" : k % 8 == 0 ? ",\n" : ", ") + cv;
            }
            if (uses_) uses_->add_type(t->elem);
            return "({ static " + aligned(el) + "const " + el + " " + arr + "[" + n + "] = { " + items + " }; (" + l + "){ (" + el + "*)" +
                   arr + ", " + n + ", " + n + " }; })";
        }
        // Large constant list literals (`N >= 16`): emit a `static const` table + memcpy instead
        // of thousands of sequential stores in one basic block, avoiding quadratic ISel/DSE/MISched.
        if (t->kind == TypeKind::list && e->parts->elems.size() >= 16) {
            std::vector<std::string> items;
            items.reserve(e->parts->elems.size());
            bool all_const = true;
            for (Expr* x : e->parts->elems) {
                std::string cv;
                if (!const_list_elem(x, t->elem, cv)) {
                    all_const = false;
                    break;
                }
                items.push_back(std::move(cv));
            }
            if (all_const) {
                if (uses_) uses_->add_type(t->elem);
                std::string arr = tmp(), p = tmp(), n = std::to_string(e->parts->elems.size());
                std::string s = "({ static const " + el + " " + arr + "[" + n + "] = {\n";
                for (std::size_t k = 0; k < items.size(); k++) {
                    if (k) s += (k % 8 == 0) ? ",\n" : ", ";
                    s += items[k];
                }
                s += "\n}; " + el + "* " + p + " = (" + el + "*)cx_alloc(sizeof(" + arr + ")); __builtin_memcpy(" + p + ", " + arr +
                     ", sizeof(" + arr + ")); (" + l + "){ " + p + ", " + n + ", " + n + " }; })";
                return s;
            }
        }
        std::string p = tmp(), n = std::to_string(e->parts->elems.size()), first;
        std::vector<std::string> v;
        if (std::any_of(e->parts->elems.begin(), e->parts->elems.end(), [](Expr* x) { return may_exit(x); })) {
            // An element whose working out can leave the statement, as in `[a(), try b()]`: they're
            // all worked out before there's a block, and those before it wait where they're dropped.
            std::vector<Operand> ops;
            for (Expr* x : e->parts->elems) ops.push_back({x, t->elem});
            v = sequence(ops, first, true);
        }
        std::string s = "({ " + first;
        if (stays) frames_.back().buffers.push_back(aligned(el) + el + " " + p + "[" + n + "];");
        else s += el + "* " + p + " = (" + el + "*)cx_alloc(" + n + " * sizeof(" + el + ")); ";
        for (std::size_t k = 0; k < e->parts->elems.size(); k++) {
            s += p + "[" + std::to_string(k) + "] = " + (v.empty() ? value(e->parts->elems[k], t->elem) : v[k]) + "; ";
        }
        return s + "(" + l + "){ " + p + ", " + n + ", " + n + " }; })";
    }

    // The methods of a `Deque` (D110). Its elements run from `head` round its ring, so the one `k`
    // after the first is at `head + k`, less `cap` when that's past the end.
    std::string deque_method(Expr* e) {
        Expr* recv = e->callee->lhs;
        Type* t = recv->type;
        Type* et = t->elem;
        std::string d = ctype(t), el = ctype(et), p = tmp(), v = tmp(), i = tmp(), r = tmp();
        auto arg = [&](std::size_t k, Type* want) { return value(e->args[k].value, want); };
        std::string head = "({ " + d + "* " + p + " = " + address(recv) + "; ";
        std::string view = "({ const " + d + "* " + p + " = " + address(recv) + "; ";
        if (late_receiver(e, p, head)) view = head;
        // `i`, the slot `k` places past the first.
        auto at = [&](const std::string& k) {
            return "cx_usize " + i + " = " + p + "->head + " + k + "; if (" + i + " >= " + p + "->cap) " + i + " -= " + p + "->cap; ";
        };
        auto grow = [&](const std::string& n) {
            return p + "->ptr = (" + el + "*)cx_deque_grow(" + p + "->ptr, &" + p + "->head, &" + p + "->cap, " + p + "->len, " + n +
                   ", sizeof(" + el + ")); ";
        };
        // `body` for each element, as `p->ptr[j]`, from the first.
        auto each = [&](const std::string& body) {
            std::string k = tmp(), j = tmp();
            return "for (cx_usize " + k + " = 0, " + j + " = " + p + "->head; " + k + " < " + p + "->len; " + k + "++, " + j + " = " + j +
                   " + 1 == " + p + "->cap ? 0 : " + j + " + 1) " + fill(body, {{"$j", j}}) + " ";
        };
        std::string o = e->type ? ctype(e->type) : "";
        switch (e->bmethod) {
            case BMethod::len: return "(" + expr(recv) + ").len";
            case BMethod::is_empty: return "((" + expr(recv) + ").len == 0)";
            case BMethod::capacity: return "(" + expr(recv) + ").cap";
            case BMethod::push_last:
                return head + el + " " + v + " = " + arg(0, et) + "; if (__builtin_expect(" + p + "->len >= " + p + "->cap, 0)) " + grow("1") + at(p + "->len") +
                       p + "->ptr[" + i + "] = " + v + "; " + p + "->len++; })";
            case BMethod::push_first:
                return head + el + " " + v + " = " + arg(0, et) + "; if (__builtin_expect(" + p + "->len >= " + p + "->cap, 0)) " + grow("1") + p + "->head = (" +
                       p + "->head ? " + p + "->head : " + p + "->cap) - 1; " + p + "->ptr[" + p + "->head] = " + v + "; " + p + "->len++; })";
            case BMethod::pop_first:
                return head + o + " " + r + " = " + zeros(e->type) + "; if (" + p + "->len) { " + r + ".v = " + p + "->ptr[" + p + "->head]; " +
                       opt_mark_has(e->type, r) + p + "->head = " + p + "->head + 1 == " + p + "->cap ? 0 : " + p + "->head + 1; " + p + "->len--; } " +
                       r + "; })";
            case BMethod::pop_last:
                return head + o + " " + r + " = " + zeros(e->type) + "; if (" + p + "->len) { " + p + "->len--; " + at(p + "->len") + r + ".v = " + p +
                       "->ptr[" + i + "]; " + opt_mark_has(e->type, r) + "} " + r + "; })";
            case BMethod::first:
                return view + o + " " + r + " = " + zeros(e->type) + "; if (" + p + "->len) { " + r + ".v = " + p + "->ptr[" + p + "->head]; " +
                       opt_mark_has(e->type, r) + "} " + r + "; })";
            case BMethod::last:
                return view + o + " " + r + " = " + zeros(e->type) + "; if (" + p + "->len) { " + at(p + "->len - 1") + r + ".v = " + p + "->ptr[" + i +
                       "]; " + opt_mark_has(e->type, r) + "} " + r + "; })";
            case BMethod::clear:
                return head + (is_copy(et) ? std::string() : each(drop_fn(et) + "(&" + p + "->ptr[$j]);")) + p + "->len = 0; " + p +
                       "->head = 0; })";
            case BMethod::reserve:
                return head + "cx_usize " + v + " = " + arg(0, e->args[0].value->type) + "; if (" + v + " > " + p + "->cap - " + p +
                       "->len) " + grow(v) + "})";
            case BMethod::contains:
                return InOrder() << view << el << " " << v << " = " << arg(0, et) << "; cx_bool " << r << " = 0; " <<
                       each("if (" + equal(et, p + "->ptr[$j]", v, true) + ") { " + r + " = 1; break; }") << r << "; })";
            default: return "0";
        }
    }

    // A view of the text has to last across the next operand too. If the owner can
    // change in that operand, the bytes wait in a temporary of the whole statement.
    std::string text_before(Expr* text, Expr* next, Expr* last = nullptr) {
        if (next || last) {
            const Expr* at = text_of(text);
            if (at->type->kind == TypeKind::string && is_place(at) && !at->temp &&
                ((next && disturbs(next, at)) || (last && disturbs(last, at)))) {
                std::string decls;
                std::string v = kept_copy({text, text->type, Pass::text}, decls);
                return wrap(decls, v);
            }
        }
        return text_view(text);
    }

    // `s.split(x).join(sep)`, `s.lines().join(sep)` or `s.split_whitespace().join(sep)`: the parts
    // go straight into the new text, with no list of them made.
    std::string join_parts(Expr* e) {
        Expr* parts = e->callee->lhs;
        std::string src = tmp(), split = tmp(), sep = tmp(), r = tmp(), at = tmp(), part = tmp(), first = tmp(), next;
        Expr* delimiter = parts->bmethod == BMethod::split ? parts->args[0].value : nullptr;
        Expr* separator = e->args[0].value;
        std::string out = "({ cx_str " + src + " = " + text_before(parts->callee->lhs, delimiter, separator) + "; ";
        if (parts->bmethod == BMethod::split) {
            out += "cx_str " + split + " = " + text_before(delimiter, separator) + "; ";
            next = "cx_text_split_next(" + src + ", " + split + ", &" + at + ", &" + part + ")";
        } else {
            next = std::string(parts->bmethod == BMethod::lines ? "cx_text_lines_next(" : "cx_text_words_next(") + src + ", &" + at +
                   ", &" + part + ")";
        }
        return out + "cx_str " + sep + " = " + text_view(e->args[0].value) + "; cx_String " + r + " = {0, 0, 0}; cx_string_reserve(&" + r +
               ", " + src + ".len); cx_usize " + at + " = 0; cx_str " + part + "; cx_bool " + first + " = 1; while (" + next + ") { if (!" +
               first + ") cx_string_push_str(&" + r + ", " + sep + "); " + first + " = 0; cx_string_push_str(&" + r + ", " + part + "); } " +
               r + "; })";
    }

    // A part of text, `view`, a `cx_str`, as a `String` that's kept: a copy, or a `String` that
    // views the same bytes where the ownership pass saw that's safe (CLX-293).
    // A part of the `var` String it's given to is a view while the var holds one, and a copy while
    // it owns its bytes, which the assignment frees (CLX-310).
    // A later offset or separator can replace the source in the very statement
    // that binds the result. A view into text_before's temporary cannot escape it.
    static bool lasting_part(const Expr* e) {
        const Expr* base = text_of(e->kind == ExprKind::slice ? e->lhs : e->callee->lhs);
        if (base->type->kind != TypeKind::string || !is_place(base)) return true;
        while (e != base) {
            if (e->kind == ExprKind::slice) {
                if (disturbs(e->rhs, base)) return false;
                e = e->lhs;
            } else {
                for (const Arg& arg : e->args) if (disturbs(arg.value, base)) return false;
                e = e->callee->lhs;
            }
        }
        return true;
    }

    static bool views_parts(const Expr* e) { return e->view_parts && lasting_part(e); }

    std::string keep_part(const Expr* e, const std::string& view) {
        if (e->parts->part_of_var && lasting_part(e)) {
            std::string v = tmp();
            return "({ cx_str " + v + " = " + view + "; cx_string_part_of(" + v + ", " + local_name(e->parts->part_of_var) + ".cap); })";
        }
        return (views_parts(e) ? "cx_str_view(" : "cx_string_from(") + view + ")";
    }

    // A `List<String>` the runtime built, as a `cx_StringList`, in the list type's own layout.
    std::string string_list(const std::string& call, const Type* t) {
        std::string r = tmp();
        return "({ cx_StringList " + r + " = " + call + "; (" + ctype(t) + "){ .ptr = " + r + ".ptr, .len = " + r + ".len, .cap = " + r +
               ".cap }; })";
    }

    // Text that's only looked at, as a `cx_str`: a part of a `String` isn't copied.
    std::string text_view(Expr* e) {
        if (auto it = held_indexes_.find(e); it != held_indexes_.end()) return it->second;
        if (is_part(e)) return part_view(e);
        return e->type->kind == TypeKind::string ? "cx_sv(" + expr(e) + ")" : expr(e);
    }

    // A part of some text: a slice, or what `trim`, `trim_start`, `trim_end`, `trim_prefix` or
    // `trim_suffix` gives. It's a view of the same bytes where it's only looked at, and copied only
    // where it's kept, so `line.trim() == "stop"` copies nothing.
    static bool is_part(const Expr* e) {
        if (e->kind == ExprKind::slice) return e->type->kind != TypeKind::list;  // a list's is a new list
        if (e->kind != ExprKind::call || e->call != CallKind::builtin_method) return false;
        switch (e->bmethod) {
            case BMethod::text_trim: case BMethod::text_trim_start: case BMethod::text_trim_end: case BMethod::trim_prefix:
            case BMethod::trim_suffix:
                return e->callee->lhs->type->kind == TypeKind::string || e->callee->lhs->type->kind == TypeKind::str;
            default: return false;
        }
    }

    // A part, as a `cx_str` of the bytes it's a part of.
    std::string part_view(Expr* e) {
        if (e->kind == ExprKind::slice) return slice_view(e);
        Expr* next = e->args.empty() ? nullptr : e->args[0].value;
        std::string p = tmp(), view = "({ cx_str " + p + " = " + text_before(e->callee->lhs, next) + "; ";
        switch (e->bmethod) {
            case BMethod::text_trim: return view + "cx_text_trim(" + p + ", 3); })";
            case BMethod::text_trim_start: return view + "cx_text_trim(" + p + ", 1); })";
            case BMethod::text_trim_end: return view + "cx_text_trim(" + p + ", 2); })";
            case BMethod::trim_prefix: return view + "cx_text_trim_prefix(" + p + ", " + text_view(e->args[0].value) + "); })";
            default: return view + "cx_text_trim_suffix(" + p + ", " + text_view(e->args[0].value) + "); })";
        }
    }

    // A list or string inside a collection can move when the slice bounds are
    // computed. Evaluate its indexes in turn but locate the element afterwards.
    static bool slice_moves(Expr* e) {
        return is_place(e->lhs) && through_memory(e->lhs) && disturbs(e->rhs, e->lhs);
    }

    // Where the elements of `xs[a..b]` are: the declarations that work out the list, then the ends, in
    // order, and check them; the names of the two ends; and the address of the first element.
    struct SliceRange {
        std::string decls, lo, end, src;
    };
    SliceRange slice_range(Expr* e) {
        Expr* base = e->lhs;
        Expr* r = e->rhs;
        Type* bt = base->type;
        // An array isn't copied either: it's read as the ends leave it, as an index leaves it.
        std::vector<Operand> ops = {{base, bt, bt->kind == TypeKind::array ? Pass::mut_address : Pass::address}};
        if (r->lhs) ops.push_back({r->lhs, r->lhs->type});
        if (r->rhs) ops.push_back({r->rhs, r->rhs->type});
        SliceRange out;
        std::vector<std::string> v;
        if (slice_moves(e)) {
            std::vector<const Expr*> keys;
            hold_indexes(base, r, out.decls, keys);
            std::string at = address(base);
            for (const Expr* k : keys) held_indexes_.erase(k);
            ops.erase(ops.begin());
            v = sequence(ops, out.decls, true);
            v.insert(v.begin(), at);
        } else {
            v = sequence(ops, out.decls);
            if (r->rhs) v.back() = settled(r->rhs, v.back(), out.decls);
        }
        std::string b = tmp();
        out.lo = tmp();
        out.end = tmp();
        bool array = bt->kind == TypeKind::array;
        std::string len = array ? std::to_string(bt->length) : b + "->len";
        out.src = b + (array ? "->v" : "->ptr") + " + " + out.lo;
        out.decls += "const " + ctype(bt) + "* " + b + " = " + v[0] + "; cx_usize " + out.lo + " = " +
                     (r->lhs ? v[1] : std::string("0")) + "; cx_usize " + out.end + " = cx_slice_end(" + out.lo + ", " +
                     (r->rhs ? v.back() : len) + ", " + (r->rhs && r->inclusive ? "1" : "0") + ", " + len + ", " +
                     location(e->span) + "); ";
        return out;
    }

    // `xs[a..b]` of a list or an array: a new list of copies of those elements, in one allocation
    // (CLX-111).
    std::string list_slice(Expr* e) {
        Type* et = e->lhs->type->elem;
        std::string lt = ctype(e->type), el = ctype(et);
        SliceRange r = slice_range(e);
        std::string n = tmp(), out = tmp(), i = tmp();
        const std::string& src = r.src;
        std::string s = "({ " + r.decls + "cx_usize " + n + " = " + r.end + " - " + r.lo + "; " + lt + " " + out + " = {0}; if (" +
                        n + ") { " + out + ".ptr = (" + el + "*)cx_alloc(" + n + " * sizeof(" + el + ")); " + out + ".len = " + out +
                        ".cap = " + n + "; ";
        if (is_copy(et)) {
            s += "__builtin_memcpy(" + out + ".ptr, " + src + ", " + n + " * sizeof(" + el + ")); ";
        } else {
            s += "for (cx_usize " + i + " = 0; " + i + " < " + n + "; " + i + "++) " + out + ".ptr[" + i + "] = " + copy_fn(et) + "(&(" +
                 src + ")[" + i + "]); ";
        }
        return s + "} " + out + "; })";
    }

    // `s[a..b]` as a `cx_str` of the same bytes. The text is found first and then the offsets, in
    // Java's order. A `String` that's a place is reached through a pointer and viewed after the
    // offsets are worked out, so it's viewed as they leave it.
    std::string slice_view(Expr* e) {
        Expr* base = e->lhs;
        Expr* r = e->rhs;
        std::string b = tmp(), lo = tmp(), hi = tmp(), out = "({ ";
        bool owned_place = base->type->kind == TypeKind::string && is_place(base);
        std::string p;
        if (owned_place) {
            if (slice_moves(e)) {
                std::vector<const Expr*> keys;
                hold_indexes(base, r, out, keys);
                p = place_address(base);
                for (const Expr* k : keys) held_indexes_.erase(k);
            } else {
                p = tmp();
                out += "const cx_String* " + p + " = &" + place(base) + "; ";
            }
        } else {
            // A part of a part is a view of the first text, unless the offsets can change that:
            // then the first part is copied.
            out += "cx_str " + b + " = " + text_before(base, r) + "; ";
        }
        out += "cx_usize " + lo + " = " + (r->lhs ? value(r->lhs, r->lhs->type) : std::string("0")) + "; ";
        if (r->rhs) out += "cx_usize " + hi + " = " + value(r->rhs, r->rhs->type) + "; ";
        if (owned_place) out += "cx_str " + b + " = cx_sv(*" + p + "); ";
        if (!r->rhs) out += "cx_usize " + hi + " = " + b + ".len; ";
        return out + "cx_str_slice(" + b + ", " + lo + ", " + hi + ", " + (r->inclusive ? "1" : "0") + ", " + location(e->span) + "); })";
    }

    // D123: a type's shape, which an export and the `find` that asks for it must agree on: what
    // it is, with the C name, fields and variants of each struct and enum in it, all the way
    // down. One that comes again is only named, so a type that holds itself ends.
    void shape(const Type* t, std::string& s, std::unordered_set<const Type*>& seen) const {
        auto inner = [&](const char* kind, const Type* e) {
            s += kind;
            s += "<";
            shape(e, s, seen);
            s += ">";
        };
        switch (t->kind) {
            case TypeKind::struct_: case TypeKind::enum_: {
                s += t->item->c_name;
                if (!seen.insert(t).second) return;
                if (t->kind == TypeKind::struct_) {
                    if (t->item->repr_c) s += t->item->c_union ? "@repr(c_union)" : "@repr(c)";  // the same fields can have different offsets
                    s += "{";
                    for (const FieldDecl& f : t->item->fields) {
                        s += std::string(text(f.name)) + ":";
                        shape(f.resolved, s, seen);
                        s += ",";
                    }
                    s += "}";
                    return;
                }
                s += ":" + std::string(t->repr->name) + "{";
                for (const VariantDecl& v : t->item->variants) {
                    s += std::string(text(v.name)) + "=" + std::to_string(v.tag) + "(";
                    for (const Type* x : v.types) {
                        shape(x, s, seen);
                        s += ",";
                    }
                    s += ")";
                }
                s += "}";
                return;
            }
            case TypeKind::optional: inner("optional", t->elem); return;
            case TypeKind::array:
                inner("array", t->elem);
                s += std::to_string(t->length);
                return;
            case TypeKind::list: inner(t->heap ? "heap" : t->shared ? "shared" : t->boxed ? "box" : t->arena_list ? "arena_list" : "list", t->elem); return;
            case TypeKind::deque: inner("deque", t->elem); return;
            case TypeKind::slot_map: inner("slot_map", t->elem); return;
            case TypeKind::handle: inner("handle", t->elem); return;
            case TypeKind::set: inner(("set" + std::to_string(static_cast<int>(t->table))).c_str(), t->elem); return;
            case TypeKind::map:
                s += "map" + std::to_string(static_cast<int>(t->table));
                inner("", t->key);
                inner("", t->elem);
                return;
            case TypeKind::sender: inner("sender", t->elem); return;
            case TypeKind::receiver: inner("receiver", t->elem); return;
            case TypeKind::pointer: inner(t->is_const ? "const_ptr" : "ptr", t->elem); return;
            case TypeKind::tuple:
                s += "tuple(";
                for (const Type* x : t->elems) {
                    shape(x, s, seen);
                    s += ",";
                }
                s += ")";
                return;
            case TypeKind::fn_:
                s += t->c_abi ? "c_fn(" : t->unsafe_fn ? "unsafe_fn(" : "fn(";
                for (std::size_t i = 0; i < t->elems.size(); i++) {
                    s += std::to_string(t->modes[i]);
                    shape(t->elems[i], s, seen);
                    s += ",";
                }
                s += ")";
                shape(t->elem, s, seen);
                return;
            default: s += t->name; return;  // the primitives, text, and the handles
        }
    }

    std::string shape_hash(const Type* t) const {
        std::string s = "layout2;";  // struct fields are packed by alignment (no layout1 library matches)
        std::unordered_set<const Type*> seen;
        shape(t, s, seen);
        std::uint64_t h = 0xcbf29ce484222325ull;
        for (unsigned char c : s) h = (h ^ c) * 0x100000001b3ull;
        char buf[24];
        std::snprintf(buf, sizeof buf, "0x%016llxull", static_cast<unsigned long long>(h));
        return buf;
    }

    // What a library exports, for `cx_library` (D123): each function under its own name, with
    // its type for messages and its shape for `find`.
    std::string exports() {
        std::string s = "\nconst cx_lib_export* cx_lib_exports(cx_usize* count) {\n    static const cx_lib_export e[] = {\n";
        for (const Program::Export& x : prog_.exports) {
            s += "        {" + c_string_literal(text(x.fn->name)) + ", (void*)&" + std::string(x.fn->c_name) + ", " +
                 c_string_literal(x.type->name) + ", " + shape_hash(x.type) + "},\n";
        }
        return s + "    };\n    *count = " + std::to_string(prog_.exports.size()) + ";\n    return e;\n}\n";
    }

    // `Library.open(path)`, `lib.find<F>(name)`, `lib.has(name)` and `lib.close()` (D123). Opening
    // and finding give a result, with the reason in a `String` when they fail.
    std::string library_method(Expr* e) {
        Type* rt = e->type;
        if (e->bmethod == BMethod::lib_open) {
            std::string l = tmp(), m = tmp();
            return InOrder() << "({ cx_Library " << l << "; cx_String " << m << "; cx_lib_open(" << text_view(e->args[0].value) << ", &" << l <<
                   ", &" << m << ") ? " << variant_value(rt, 0, {l}) << " : " << variant_value(rt, 1, {m}) << "; })";
        }
        Expr* recv = e->callee->lhs;
        Type* t = recv->type;
        switch (e->bmethod) {
            case BMethod::lib_find: {
                std::string r = tmp(), n = tmp(), m = tmp(), p = tmp();
                const Type* f = rt->args[0];
                return InOrder() << "({ const cx_Library* " << r << " = " << address(recv) << "; cx_str " << n << " = " <<
                       text_view(e->args[0].value) << "; cx_String " << m << "; void* " << p << " = cx_lib_find(" << r << ", " << n <<
                       ", " << c_string_literal(f->name) << ", " << shape_hash(f) << ", &" << m << "); " << p << " ? " <<
                       variant_value(rt, 0, {"(" + ctype(f) + ")" + p}) << " : " << variant_value(rt, 1, {m}) << "; })";
            }
            case BMethod::lib_has: {
                std::string r = tmp();
                return InOrder() << "({ const cx_Library* " << r << " = " << address(recv) << "; cx_lib_has(" << r << ", " <<
                       text_view(e->args[0].value) << "); })";
            }
            case BMethod::lib_close: {
                std::string h = tmp();
                return "({ cx_Library " + h + " = " + value(recv, t) + "; cx_lib_close(&" + h + "); })";
            }
            default: return "0";
        }
    }

    // `Thread.spawn(task)`: the task moves to the heap, where the new thread finds it, and a
    // function of its own moves it back out and calls its `run` (D121).
    std::string spawn(Expr* e) {
        Expr* a = e->args[0].value;
        Type* at = a->type;
        std::string c = ctype(at), name = "cx_task_" + std::string(fn_->c_name) + "_" + tmp().substr(4);
        Item* run = e->item;
        if (uses_) uses_->add_fn(run);
        helpers_ += "static void " + name + "(void* p) {\n    " + c + " t = *(" + c + "*)p;\n    cx_free(p, sizeof(" + c +
                    "));\n    " + std::string(run->c_name) + "(t);\n}\n\n";
        std::string b = tmp(), first;
        std::string v = value_before_block(a, at, first);
        return "({ " + first + c + "* " + b + " = (" + c + "*)cx_alloc(sizeof(" + c + ")); *" + b + " = " + v +
               "; cx_thread_spawn(" + name + ", " + b + "); })";
    }

    // The methods of the ends of a queue, and of a thread.
    std::string handle_method(Expr* e) {
        Expr* recv = e->callee->lhs;
        Type* t = recv->type;
        switch (e->bmethod) {
            case BMethod::queue_send: {
                std::string decls, m = tmp();
                std::vector<std::string> v = sequence({{recv, t, Pass::mut_address}, {e->args[0].value, t->elem}}, decls);
                return wrap(decls, "({ " + ctype(t->elem) + " " + m + " = " + v[1] + "; cx_queue_send(" + v[0] + ", &" + m + ", " + location(e->span) +
                            // With no receiver left, it drops the message, as the C that contracts are checked on shows.
                            (lowering_ && !is_copy(t->elem) ? ", " + drop_fn(t->elem) : std::string()) + "); })");
            }
            case BMethod::queue_next: case BMethod::queue_wait: {
                std::string o = tmp(), ot = ctype(e->type);
                return "({ " + ot + " " + o + " = " + zeros(e->type) + "; " + (is_niche_opt(e->type) ? "(void)" : o + ".has = ") + "cx_queue_" + (e->bmethod == BMethod::queue_next ? "next" : "wait") +
                       "(" + address(recv) + ", &" + o + ".v, " + location(e->span) + "); " + o + "; })";
            }
            case BMethod::queue_wait_for: {
                std::string decls, o = tmp(), ot = ctype(e->type);
                Expr* ns = e->args[0].value;
                std::vector<std::string> v = sequence({{recv, t, Pass::mut_address}, {ns, ns->type}}, decls);
                return wrap(decls, "({ " + ot + " " + o + " = " + zeros(e->type) + "; " + (is_niche_opt(e->type) ? "(void)" : o + ".has = ") + "cx_queue_wait_for(" + v[0] + ", &" + o +
                                       ".v, " + v[1] + ", " + location(e->span) + "); " + o + "; })");
            }
            case BMethod::queue_sender: return "cx_queue_sender(" + address(recv) + ")";
            // A sender's copy is another end, as `share()` makes; nothing else here is copied.
            case BMethod::queue_share: case BMethod::copy:
                return std::string(t->kind == TypeKind::sender ? "cx_queue_share_sender(" : "cx_queue_share_receiver(") + address(recv) + ")";
            case BMethod::queue_close: case BMethod::thread_join: {
                std::string h = tmp();
                if (e->bmethod == BMethod::thread_join) {
                    return "({ cx_Thread " + h + " = " + value(recv, t) + "; cx_thread_join(&" + h + ", " + location(e->span) + "); })";
                }
                return "({ " + ctype(t) + " " + h + " = " + value(recv, t) + "; " + drop_fn(t) + "(&" + h + "); })";
            }
            default: return "0";
        }
    }

    std::string simd_builtin(Expr* e) {
        auto arg = [&](std::size_t i, Type* want) { return value(e->args[i].value, want); };
        Type* rt = e->type;
        switch (e->bmethod) {
            case BMethod::simd_zero:
                return "((" + ctype(rt) + "){0})";
            case BMethod::simd_splat:
                return "((" + ctype(rt) + ")(" + arg(0, rt->elem) + "))";
            case BMethod::simd_new: {
                std::vector<Operand> ops;
                for (const Arg& a : e->args) ops.push_back({a.value, rt->elem});
                std::string decls;
                std::vector<std::string> v = sequence(ops, decls);
                std::string s = "((" + ctype(rt) + "){";
                for (std::size_t i = 0; i < v.size(); i++) s += (i ? ", " : "") + v[i];
                return wrap(decls, s + "})");
            }
            case BMethod::simd_from_halves: {
                std::string lo = tmp(), hi = tmp(), hc = ctype(e->args[0].value->type);
                std::string s = InOrder() << "({ " << hc << " " << lo << " = " << arg(0, e->args[0].value->type) << "; " << hc << " " << hi <<
                                " = " << arg(1, e->args[1].value->type) << "; __builtin_shufflevector(" << lo << ", " << hi;
                for (std::uint64_t i = 0; i < rt->length; i++) s += ", " + std::to_string(i);
                return s + "); })";
            }
            case BMethod::simd_load:
                return "cx_simd_load_" + std::string(rt->name) + "(" + arg(0, e->args[0].value->type) + ")";
            case BMethod::simd_load_array: {
                std::string a = tmp(), at = ctype(e->args[0].value->type);
                return "({ " + at + " " + a + " = " + arg(0, e->args[0].value->type) + "; cx_simd_load_" +
                       std::string(rt->name) + "(" + a + ".v); })";
            }
            case BMethod::simd_from_bits: {
                std::string s = tmp(), d = tmp();
                return "({ " + ctype(e->args[0].value->type) + " " + s + " = " + arg(0, e->args[0].value->type) + "; " +
                       ctype(rt) + " " + d + "; __builtin_memcpy(&" + d + ", &" + s + ", sizeof(" + d + ")); " + d + "; })";
            }
            case BMethod::simd_load_u8:
                return "cx_simd_load_u8_" + std::string(rt->name) + "(" + arg(0, e->args[0].value->type) + ")";
            case BMethod::simd_from_u64_bytes:
                return "cx_simd_from_u64_bytes_i32x8(" + arg(0, e->args[0].value->type) + ")";
            case BMethod::simd_from_u32_bytes:
                return "cx_simd_from_u32_bytes_i32x4(" + arg(0, e->args[0].value->type) + ")";
            case BMethod::simd_shuffle: {
                std::string a = tmp(), b = tmp(), vc = ctype(rt);
                std::string s = InOrder() << "({ " << vc << " " << a << " = " << arg(0, rt) << "; " << vc << " " << b << " = " << arg(1, rt) <<
                                "; __builtin_shufflevector(" << a << ", " << b;
                for (std::size_t i = 2; i < e->args.size(); i++) {
                    s += ", " + std::to_string(static_cast<std::int64_t>(e->args[i].value->const_bits));
                }
                return s + "); })";
            }
            default: break;
        }
        Expr* recv = e->callee->lhs;
        Type* t = recv->type;
        std::string vc = ctype(t);
        std::string r = tmp();
        switch (e->bmethod) {
            case BMethod::simd_store:
                return InOrder() << "({ " << vc << " " << r << " = " << value(recv, t) << "; cx_simd_store_" << std::string(t->name) << "(" <<
                       arg(0, e->args[0].value->type) << ", " << r << "); })";
            case BMethod::simd_to_array: {
                std::string a = tmp(), at = ctype(rt);
                return "({ " + vc + " " + r + " = " + value(recv, t) + "; " + at + " " + a + "; cx_simd_store_" +
                       std::string(t->name) + "(" + a + ".v, " + r + "); " + a + "; })";
            }
            case BMethod::simd_lo:
            case BMethod::simd_hi: {
                std::uint64_t off = e->bmethod == BMethod::simd_hi ? rt->length : 0;
                std::string s = "({ " + vc + " " + r + " = " + value(recv, t) + "; __builtin_shufflevector(" + r + ", " + r;
                for (std::uint64_t i = 0; i < rt->length; i++) s += ", " + std::to_string(off + i);
                return s + "); })";
            }
            case BMethod::simd_with: {
                std::string idx = tmp(), val = tmp();
                std::string ix = e->args[0].value->has_bits && e->args[0].value->const_bits < t->length
                    ? std::to_string(e->args[0].value->const_bits)
                    : "cx_index(" + idx + ", " + std::to_string(t->length) + "u, " + location(e->args[0].value->span) + ")";
                return InOrder() << "({ " << vc << " " << r << " = " << value(recv, t) << "; cx_usize " << idx << " = " <<
                       arg(0, e->args[0].value->type) << "; " << ctype(t->elem) << " " << val << " = " << arg(1, t->elem) <<
                       "; " << r << "[" << ix << "] = " << val << "; " << r << "; })";
            }
            case BMethod::simd_abs:
                if (is_simd_float(t)) return "__builtin_elementwise_abs(" + value(recv, t) + ")";
                {
                    std::string uc = simd_unsigned_c(t);
                    return "({ " + vc + " " + r + " = " + value(recv, t) + "; (" + r + " < (" + vc + ")(0)) ? ((" + vc +
                           ")((" + uc + ")(0) - (" + uc + ")" + r + ")) : " + r + "; })";
                }
            case BMethod::simd_sqrt: return "__builtin_elementwise_sqrt(" + value(recv, t) + ")";
            case BMethod::simd_floor: return "__builtin_elementwise_floor(" + value(recv, t) + ")";
            case BMethod::simd_ceil: return "__builtin_elementwise_ceil(" + value(recv, t) + ")";
            case BMethod::simd_rint: return "__builtin_elementwise_rint(" + value(recv, t) + ")";
            case BMethod::simd_mul_add: {
                std::string a = tmp(), b = tmp();
                return InOrder() << "({ " << vc << " " << r << " = " << value(recv, t) << "; " << vc << " " << a << " = " << arg(0, t) << "; " <<
                       vc << " " << b << " = " << arg(1, t) << "; __builtin_elementwise_fma(" << r << ", " << a << ", " << b << "); })";
            }
            case BMethod::simd_min: {
                std::string b = tmp();
                std::string fn = is_simd_float(t) ? "cx_simd_min_" + std::string(t->name) : "__builtin_elementwise_min";
                return InOrder() << "({ " << vc << " " << r << " = " << value(recv, t) << "; " << vc << " " << b << " = " << arg(0, t) << "; " <<
                       fn << "(" << r << ", " << b << "); })";
            }
            case BMethod::simd_max: {
                std::string b = tmp();
                std::string fn = is_simd_float(t) ? "cx_simd_max_" + std::string(t->name) : "__builtin_elementwise_max";
                return InOrder() << "({ " << vc << " " << r << " = " << value(recv, t) << "; " << vc << " " << b << " = " << arg(0, t) << "; " <<
                       fn << "(" << r << ", " << b << "); })";
            }
            case BMethod::simd_fast_min: {
                std::string b = tmp();
                return InOrder() << "({ " << vc << " " << r << " = " << value(recv, t) << "; " << vc << " " << b << " = " << arg(0, t) <<
                       "; (" << r << " < " << b << ") ? " << r << " : " << b << "; })";
            }
            case BMethod::simd_fast_max: {
                std::string b = tmp();
                return InOrder() << "({ " << vc << " " << r << " = " << value(recv, t) << "; " << vc << " " << b << " = " << arg(0, t) <<
                       "; (" << r << " > " << b << ") ? " << r << " : " << b << "; })";
            }
            case BMethod::simd_clamp: {
                std::string lo = tmp(), hi = tmp();
                std::string fn_min = is_simd_float(t) ? "cx_simd_min_" + std::string(t->name) : "__builtin_elementwise_min";
                std::string fn_max = is_simd_float(t) ? "cx_simd_max_" + std::string(t->name) : "__builtin_elementwise_max";
                return InOrder() << "({ " << vc << " " << r << " = " << value(recv, t) << "; " << vc << " " << lo << " = " << arg(0, t) << "; " <<
                       vc << " " << hi << " = " << arg(1, t) << "; " << fn_min << "(" << fn_max << "(" << r << ", " << lo << "), " << hi << "); })";
            }
            case BMethod::simd_eq: case BMethod::simd_ne:
            case BMethod::simd_lt: case BMethod::simd_le:
            case BMethod::simd_gt: case BMethod::simd_ge: {
                const char* op = e->bmethod == BMethod::simd_eq ? " == " : e->bmethod == BMethod::simd_ne ? " != "
                               : e->bmethod == BMethod::simd_lt ? " < "  : e->bmethod == BMethod::simd_le ? " <= "
                               : e->bmethod == BMethod::simd_gt ? " > "  : " >= ";
                std::string b = tmp();
                return InOrder() << "({ " << vc << " " << r << " = " << value(recv, t) << "; " << vc << " " << b << " = " << arg(0, t) <<
                       "; (" << ctype(rt) << ")(" << r << op << b << "); })";
            }
            case BMethod::simd_select: {
                std::string a = tmp(), b = tmp(), mc = simd_signed_c(t), tc = ctype(rt);
                return InOrder() << "({ " << mc << " " << r << " = (" << mc << ")" << value(recv, t) << "; " << tc << " " << a << " = " <<
                       arg(0, rt) << "; " << tc << " " << b << " = " << arg(1, rt) << "; (" << r << " < (" << mc << ")(0)) ? " << a << " : " << b << "; })";
            }
            case BMethod::simd_movemask:
                return "cx_simd_movemask_" + std::string(t->name) + "(" + value(recv, t) + ")";
            case BMethod::simd_any:
                return "(cx_simd_movemask_" + std::string(t->name) + "(" + value(recv, t) + ") != 0u)";
            case BMethod::simd_all:
                return "(cx_simd_movemask_" + std::string(t->name) + "(" + value(recv, t) + ") == " + simd_all_mask(t) + ")";
            case BMethod::simd_permute: {
                std::string idx = tmp();
                return InOrder() << "({ " << vc << " " << r << " = " << value(recv, t) << "; cx_i32x8 " << idx << " = " << arg(0, e->args[0].value->type) <<
                       "; cx_simd_permute_" << std::string(t->name) << "(" << r << ", " << idx << "); })";
            }
            case BMethod::simd_madd: {
                std::string b = tmp();
                return InOrder() << "({ " << vc << " " << r << " = " << value(recv, t) << "; " << vc << " " << b << " = " << arg(0, t) <<
                       "; cx_simd_madd_" << std::string(t->name) << "(" << r << ", " << b << "); })";
            }
            case BMethod::simd_reduce_add:
            case BMethod::simd_reduce_min:
            case BMethod::simd_reduce_max: {
                std::string acc = tmp(), i = tmp(), ec = ctype(t->elem);
                std::string step;
                if (e->bmethod == BMethod::simd_reduce_add) {
                    if (is_simd_float(t)) step = acc + " = " + acc + " + " + r + "[" + i + "];";
                    else step = acc + " = (" + ec + ")((" + wide_unsigned(t->elem) + ")" + acc + " + (" + wide_unsigned(t->elem) + ")" + r + "[" + i + "]);";
                } else {
                    std::string fn = std::string(e->bmethod == BMethod::simd_reduce_min ? "cx_min_" : "cx_max_") + helper(t->elem);
                    step = acc + " = " + fn + "(" + acc + ", " + r + "[" + i + "]);";
                }
                return "({ " + vc + " " + r + " = " + value(recv, t) + "; " + ec + " " + acc + " = " + r + "[0]; for (cx_usize " +
                       i + " = 1; " + i + " < " + std::to_string(t->length) + "u; " + i + "++) { " + step + " } " + acc + "; })";
            }
            case BMethod::simd_to_bits:
            case BMethod::simd_bitcast: {
                std::string d = tmp();
                return "({ " + vc + " " + r + " = " + value(recv, t) + "; " + ctype(rt) + " " + d +
                       "; __builtin_memcpy(&" + d + ", &" + r + ", sizeof(" + d + ")); " + d + "; })";
            }
            case BMethod::simd_to_f32x4:
            case BMethod::simd_to_f64x4:
            case BMethod::simd_to_f32x8:
            case BMethod::simd_to_f64x2:
            case BMethod::simd_trunc_i32x4:
            case BMethod::simd_trunc_i32x8:
                return "__builtin_convertvector(" + value(recv, t) + ", " + ctype(rt) + ")";
            default: return "0";
        }
    }

    // What `unsafe` code reads or writes at the pointer `at`. C lets clang take two pointers to
    // different types for different places, and `cast` makes such a pair, so a release build says
    // this one may be any place. A byte may already. Clang forgets that for a struct as a whole, whose
    // fields it then takes to be of their own types, so one is copied as bytes.
    std::string any_ptr(const std::string& at, const Type* t) {
        if (!opt_.release || (t->kind == TypeKind::int_ && approx_bytes(t) == 1)) return at;
        return "CX_ANY(" + ctype(t) + ", " + at + ")";
    }
    bool by_bytes(const Type* t) const {
        switch (t->kind) {
            case TypeKind::bool_: case TypeKind::int_: case TypeKind::char_: case TypeKind::rune:
            case TypeKind::float_: case TypeKind::simd: case TypeKind::pointer: case TypeKind::unit: return false;
            default: return opt_.release;
        }
    }
    std::string read_any(const std::string& at, const Type* t) {
        if (!by_bytes(t)) return "(*(" + any_ptr(at, t) + "))";
        std::string v = tmp();
        return "({ " + ctype(t) + " " + v + "; __builtin_memcpy(&" + v + ", " + at + ", sizeof " + v + "); " + v + "; })";
    }
    // `v` is a variable that holds what's written.
    std::string write_any(const std::string& at, const Type* t, const std::string& v) {
        if (!by_bytes(t)) return "*(" + any_ptr(at, t) + ") = " + v;
        return "__builtin_memcpy(" + at + ", &" + v + ", sizeof " + v + ")";
    }

    // The methods of `String` and `List`, and `x.copy()`. Each finds the value it's called on,
    // then works out its arguments in order.
    std::string builtin_method(Expr* e) {
        if (e->bmethod >= BMethod::simd_splat && e->bmethod <= BMethod::simd_trunc_i32x8) return simd_builtin(e);
        Expr* recv = e->callee->lhs;
        Type* t = recv->type;
        // For a method whose arguments relocate the receiver, keep the
        // arguments, then find the receiver where they left it.
        std::vector<std::string> saved;
        auto arg = [&](std::size_t i, Type* want) {
            return saved.empty() ? value(e->args[i].value, want) : saved[i + 1];
        };
        auto text_arg = [&](std::size_t i) {
            return saved.empty() ? text_view(e->args[i].value) : saved[i + 1];
        };
        auto changes_receiver = [&] {
            return is_place(recv) && std::any_of(e->args.begin(), e->args.end(), [&](const Arg& a) {
                return disturbs(a.value, recv);
            });
        };
        if (e->bmethod == BMethod::thread_spawn) return spawn(e);
        if (e->bmethod == BMethod::lib_open) return library_method(e);
        if (t->kind == TypeKind::sender || t->kind == TypeKind::receiver || t->kind == TypeKind::thread) {
            return handle_method(e);
        }
        if (t->kind == TypeKind::library) return library_method(e);
        if (e->bmethod == BMethod::copy) {
            if (is_copy(t)) return expr(recv);  // a generic instance's `T` that's `Copy`
            // A copy a `var` String keeps, of text that outlives it: a view of the same bytes
            // (CLX-310).
            if (e->view_parts && t->kind == TypeKind::string) return "cx_str_view(cx_sv(*" + address(recv) + "))";
            return copy_fn(t) + "(" + address(recv) + ")";
        }
        if (e->bmethod == BMethod::opt_map) return optional_map(e);
        // CLX-333: the box's memory, now C's to hold, as the box moved here and isn't dropped.
        if (e->bmethod == BMethod::box_into_ptr) {
            std::string b = tmp();
            return "({ " + ctype(t) + " " + b + " = " + value(recv, t) + "; " + b + ".ptr; })";
        }
        if (e->bmethod == BMethod::take || e->bmethod == BMethod::replace) {
            // The value moves out whole, and the place holds `none` or the new value, so nothing
            // is freed twice. The indexes in the place are worked out, then the new value, and then
            // the place is found, since the value can give a list it's in other memory.
            std::string o = ctype(t), p = tmp(), r = tmp();
            if (e->bmethod == BMethod::take) {
                std::string empty = handle_inside(recv) ? "__builtin_memset(" + p + ", 0, sizeof(*" + p + "))" : opt_clear(t, "(*" + p + ")");
                return "({ " + o + "* " + p + " = " + address(recv) + "; " + o + " " + r + " = *" + p + "; " + empty + "; " + r +
                       "; })";
            }
            std::string v = tmp(), indexes;
            std::vector<const Expr*> keys;
            if (is_place(recv)) hold_indexes(recv, e->args[0].value, indexes, keys);
            std::string find = o + "* " + p + " = " + address(recv) + "; ";
            for (const Expr* k : keys) held_indexes_.erase(k);
            std::string make = ctype(t->elem) + " " + v + " = " + arg(0, t->elem) + "; ";
            return "({ " + indexes + (is_place(recv) ? make + find : find + make) + o + " " + r + " = *" + p + "; *" + p + " = " +
                   opt_some_init(t, o, v) + "; " + r + "; })";
        }
        if (e->bmethod == BMethod::hash_add) {
            Type* at = e->args[0].value->type;
            if (uses_ && hash_glue(at)) uses_->add_hash(at);
            std::string decls;
            std::vector<Operand> ops{{e->args[0].value, at}, {recv, t}};
            std::vector<std::string> v = sequence({ops[0]}, decls);
            if (in_turn(ops, 0)[0]) {
                // What's added changes the hash too, so it's worked out before the hash is read.
                std::string x = tmp();
                decls += ctype(at) + " " + x + " = " + v[0] + "; ";
                v[0] = x;
            }
            std::string h = "(" + address(recv) + ")->" + member(t, 0).substr(1);
            return wrap(decls, "(" + h + " = cx_hash_word(" + h + ", " + hash_word(at, v[0]) + "))");
        }
        if (e->bmethod == BMethod::java_hash) {
            std::string decls, x = tmp();
            std::vector<std::string> v = sequence({{recv, t}}, decls);
            return wrap(decls, "({ " + ctype(t) + " " + x + " = " + v[0] + "; " + java_hash_of(t, x) + "; })");
        }
        if (e->bmethod == BMethod::cmp) {
            // `Ordering`'s variants are -1, 0 and 1, plus one.
            std::string decls;
            std::vector<std::string> v = sequence({{recv, t}, {e->args[0].value, t}}, decls);
            // A number is compared as `(a > b) - (a < b)`, which reads each side twice, so each is
            // evaluated once first: an argument that copies a value or calls a function isn't done
            // twice, and a copy isn't made twice and freed once (CLX-516).
            if (t->kind != TypeKind::str && t->kind != TypeKind::string && !has_cmp_glue(t)) {
                std::string a = tmp(), b = tmp(), c = ctype(t);
                return wrap(decls, "({ " + c + " " + a + " = " + v[0] + "; " + c + " " + b + " = " + v[1] + "; (" + ctype(e->type) +
                                       ")(" + compare(t, a, b) + " + 1); })");
            }
            return wrap(decls, "((" + ctype(e->type) + ")(" + compare(t, v[0], v[1]) + " + 1))");
        }
        std::string p = tmp();
        if (t->kind == TypeKind::arena) {
            switch (e->bmethod) {
                case BMethod::arena_list: {
                    Type* lt = e->type;
                    std::string l = ctype(lt), el = ctype(lt->elem);
                    std::string head = "((" + l + "){ .arena = (" + expr(recv) + ").s })";
                    if (e->args.empty()) return head;
                    std::string r = tmp(), n = tmp();
                    return "({ " + l + " " + r + " = " + head + "; cx_usize " + n + " = " + arg(0, e->args[0].value->type) + "; if (" + n +
                           ") " + r + ".ptr = (" + el + "*)cx_arena_grow(" + r + ".arena, 0, &" + r + ".cap, 0, " + n + ", sizeof(" + el +
                           "), _Alignof(" + el + ")); " + r + "; })";
                }
                case BMethod::arena_reset: return "cx_arena_reset(" + address(recv) + ")";
                case BMethod::arena_used: return "cx_arena_used(" + address(recv) + ")";
                default: return "0";
            }
        }
        if (e->bmethod == BMethod::ptr_addr) return "((cx_usize)" + expr(recv) + ")";
        // CLX-389: the pointer, or the C function, at an address, as C's `(T*)addr`.
        if (e->bmethod == BMethod::addr_to_ptr || e->bmethod == BMethod::addr_to_fn) {
            return "((" + ctype(e->type) + ")(void*)" + expr(recv) + ")";
        }
        if (t->kind == TypeKind::pointer) {
            std::string pt = ctype(t);
            switch (e->bmethod) {
                case BMethod::ptr_read: return read_any(expr(recv), t->elem);
                case BMethod::ptr_write: {
                    std::string v = tmp();
                    return InOrder() << "({ " << pt << " " << p << " = " << expr(recv) << "; " << ctype(t->elem) << " " << v << " = " << arg(0, t->elem) <<
                           "; " << write_any(p, t->elem, v) << "; })";
                }
                case BMethod::ptr_read_at: {
                    std::string i = tmp();
                    return InOrder() << "({ " << pt << " " << p << " = " << expr(recv) << "; cx_usize " << i << " = " << arg(0, e->args[0].value->type) <<
                           "; " << read_any(p + " + " + i, t->elem) << "; })";
                }
                case BMethod::ptr_write_at: {
                    std::string i = tmp(), v = tmp();
                    return InOrder() << "({ " << pt << " " << p << " = " << expr(recv) << "; cx_usize " << i << " = " << arg(0, e->args[0].value->type) <<
                           "; " << ctype(t->elem) << " " << v << " = " << arg(1, t->elem) << "; " << write_any(p + " + " + i, t->elem, v) << "; })";
                }
                case BMethod::ptr_add: {
                    std::string n = tmp();
                    return InOrder() << "({ " << pt << " " << p << " = " << expr(recv) << "; cx_usize " << n << " = " << arg(0, e->args[0].value->type) <<
                           "; " << p << " + " << n << "; })";
                }
                case BMethod::ptr_copy_from:
                case BMethod::ptr_copy_overlapping: {
                    std::string s = tmp(), n = tmp();
                    const char* fn = e->bmethod == BMethod::ptr_copy_from ? "__builtin_memcpy" : "__builtin_memmove";
                    return InOrder() << "({ " << pt << " " << p << " = " << expr(recv) << "; const " << ctype(t->elem) << "* " << s << " = " <<
                           arg(0, e->args[0].value->type) << "; cx_usize " << n << " = " << arg(1, e->args[1].value->type) <<
                           "; if (" << n << ") " << fn << "(" << p << ", " << s << ", " << n << " * sizeof(" << ctype(t->elem) << ")); })";
                }
                case BMethod::ptr_zero: {
                    std::string n = tmp();
                    return InOrder() << "({ " << pt << " " << p << " = " << expr(recv) << "; cx_usize " << n << " = " << arg(0, e->args[0].value->type) <<
                           "; if (" << n << ") __builtin_memset(" << p << ", 0, " << n << " * sizeof(" << ctype(t->elem) << ")); })";
                }
                case BMethod::ptr_atomic_load_relaxed:
                case BMethod::ptr_atomic_load_acquire:
                case BMethod::ptr_atomic_load_seq_cst: {
                    std::string ord = e->bmethod == BMethod::ptr_atomic_load_relaxed   ? "__ATOMIC_RELAXED"
                                      : e->bmethod == BMethod::ptr_atomic_load_acquire ? "__ATOMIC_ACQUIRE"
                                                                                       : "__ATOMIC_SEQ_CST";
                    if (!sched_) return "__atomic_load_n(" + any_ptr(expr(recv), t->elem) + ", " + ord + ")";
                    return "({ " + pt + " " + p + " = " + expr(recv) + "; " + sched_atomic(p, 14) + "__atomic_load_n(" + any_ptr(p, t->elem) + ", " + ord + "); })";
                }
                case BMethod::ptr_atomic_store_relaxed:
                case BMethod::ptr_atomic_store_release:
                case BMethod::ptr_atomic_store_seq_cst: {
                    std::string v = tmp();
                    const char* ord = e->bmethod == BMethod::ptr_atomic_store_relaxed   ? "__ATOMIC_RELAXED"
                                      : e->bmethod == BMethod::ptr_atomic_store_release ? "__ATOMIC_RELEASE"
                                                                                        : "__ATOMIC_SEQ_CST";
                    return InOrder() << "({ " << pt << " " << p << " = " << expr(recv) << "; " << ctype(t->elem) << " " << v << " = " << arg(0, t->elem) <<
                           "; " << sched_atomic(p, 15) << "__atomic_store_n(" << any_ptr(p, t->elem) << ", " << v << ", " << ord << "); })";
                }
                case BMethod::ptr_atomic_cas_acq_rel: {
                    std::string ex = tmp(), des = tmp();
                    return InOrder() << "({ " << pt << " " << p << " = " << expr(recv) << "; " << ctype(t->elem) << " " << ex << " = " << arg(0, t->elem) <<
                           "; " << ctype(t->elem) << " " << des << " = " << arg(1, t->elem) <<
                           "; " << sched_atomic(p, 16) << "(cx_bool)__atomic_compare_exchange_n(" << any_ptr(p, t->elem) << ", &" << ex << ", " << des <<
                           ", 0, __ATOMIC_ACQ_REL, __ATOMIC_RELAXED); })";
                }
                case BMethod::ptr_atomic_fetch_add_relaxed:
                case BMethod::ptr_atomic_fetch_add_acq_rel: {
                    std::string v = tmp();
                    const char* ord = e->bmethod == BMethod::ptr_atomic_fetch_add_relaxed ? "__ATOMIC_RELAXED" : "__ATOMIC_ACQ_REL";
                    return InOrder() << "({ " << pt << " " << p << " = " << expr(recv) << "; " << ctype(t->elem) << " " << v << " = " << arg(0, t->elem) <<
                           "; " << sched_atomic(p, 16) << "__atomic_fetch_add(" << any_ptr(p, t->elem) << ", " << v << ", " << ord << "); })";
                }
                // The value found is what a failed swap goes on from, so it's read with acquire.
                case BMethod::ptr_atomic_cas_seen_acq_rel: {
                    std::string ex = tmp(), des = tmp();
                    return InOrder() << "({ " << pt << " " << p << " = " << expr(recv) << "; " << ctype(t->elem) << " " << ex << " = " << arg(0, t->elem) <<
                           "; " << ctype(t->elem) << " " << des << " = " << arg(1, t->elem) <<
                           "; " << sched_atomic(p, 16) << "(void)__atomic_compare_exchange_n(" << any_ptr(p, t->elem) << ", &" << ex << ", " << des <<
                           ", 0, __ATOMIC_ACQ_REL, __ATOMIC_ACQUIRE); " << ex << "; })";
                }
                case BMethod::ptr_atomic_exchange_acq_rel:
                case BMethod::ptr_atomic_fetch_sub_relaxed:
                case BMethod::ptr_atomic_fetch_sub_acq_rel:
                case BMethod::ptr_atomic_fetch_or_acq_rel:
                case BMethod::ptr_atomic_fetch_and_acq_rel: {
                    std::string v = tmp();
                    const char* fn = e->bmethod == BMethod::ptr_atomic_exchange_acq_rel    ? "__atomic_exchange_n"
                                     : e->bmethod == BMethod::ptr_atomic_fetch_or_acq_rel  ? "__atomic_fetch_or"
                                     : e->bmethod == BMethod::ptr_atomic_fetch_and_acq_rel ? "__atomic_fetch_and"
                                                                                           : "__atomic_fetch_sub";
                    const char* ord = e->bmethod == BMethod::ptr_atomic_fetch_sub_relaxed ? "__ATOMIC_RELAXED" : "__ATOMIC_ACQ_REL";
                    return InOrder() << "({ " << pt << " " << p << " = " << expr(recv) << "; " << ctype(t->elem) << " " << v << " = " << arg(0, t->elem) <<
                           "; " << sched_atomic(p, 16) << fn << "(" << any_ptr(p, t->elem) << ", " << v << ", " << ord << "); })";
                }
                case BMethod::ptr_is_null: return "(" + expr(recv) + " == 0)";
                // A box is a list of its one value (see `Box(v)`), whose memory `into_ptr` gave.
                case BMethod::ptr_to_box: return "((" + ctype(e->type) + "){" + expr(recv) + "})";
                case BMethod::ptr_cast: case BMethod::ptr_to_fn: return "((" + ctype(e->type) + ")(void*)" + expr(recv) + ")";
                default: return "0";
            }
        }
        if (t->kind == TypeKind::string || t->kind == TypeKind::str) {
            bool owned = t->kind == TypeKind::string;
            std::string head = "({ cx_String* " + p + " = " + mut_address(recv) + "; ";
            Expr* next = e->args.empty() ? nullptr : e->args[0].value;
            Expr* last = e->args.size() < 2 ? nullptr : e->args[1].value;
            std::string view;
            if (owned && changes_receiver() && e->bmethod != BMethod::trim_prefix && e->bmethod != BMethod::trim_suffix) {
                std::vector<Operand> ops{{recv, t, Pass::mut_address}};
                for (const Arg& a : e->args) {
                    Type* type = a.value->type;
                    bool text = type->kind == TypeKind::string || type->kind == TypeKind::str;
                    ops.push_back({a.value, type, text ? Pass::text : Pass::value});
                }
                std::string decls;
                saved = sequence(ops, decls, true);
                head = "({ " + decls + "cx_String* " + p + " = " + saved[0] + "; ";
                view = "({ " + decls + "cx_str " + p + " = cx_sv(*" + saved[0] + "); ";
            } else {
                view = "({ cx_str " + p + " = " + text_before(recv, next, last) + "; ";
            }
            // A part is only looked at, so it isn't copied to be measured.
            auto whole = [&] { return is_part(recv) ? text_view(recv) : expr(recv); };
            switch (e->bmethod) {
                case BMethod::len: return "(" + whole() + ").len";
                case BMethod::is_empty: return "((" + whole() + ").len == 0)";
                case BMethod::as_ptr: return "((cx_u8 const*)(" + whole() + ").ptr)";
                case BMethod::byte_at: {
                    std::string i = tmp();
                    return view + "cx_usize " + i + " = " + arg(0, e->args[0].value->type) + "; " + p + ".ptr[cx_index(" + i + ", " +
                           p + ".len, " + location(e->args[0].value->span) + ")]; })";
                }
                case BMethod::push: return head + "cx_string_push_rune(" + p + ", " + arg(0, e->args[0].value->type) + "); })";
                case BMethod::push_str:
                    if (e->print_into && saved.empty()) {
                        // `s.push_str("..{x}..")`: the parts print into `s`, as `write!` does in
                        // Rust, with no string built and copied between.
                        std::string decls, out;
                        if (direct_string_parts(e->args[0].value, p, decls, out, false)) {
                            return head + decls + out + "})";
                        }
                        std::string prev = tmp();
                        print_parts(e->args[0].value, decls, out);
                        return head + decls + "cx_String* " + prev + " = cx_fmt_begin(" + p + "); " + out + "cx_fmt_end(" + prev + "); })";
                    }
                    return head + "cx_string_push_str(" + p + ", " + text_arg(0) + "); })";
                case BMethod::clear: return "cx_string_clear(" + mut_address(recv) + ")";
                case BMethod::reserve: return head + "cx_string_reserve(" + p + ", " + arg(0, e->args[0].value->type) + "); })";
                case BMethod::truncate:
                    return head + "cx_string_truncate(" + p + ", " + arg(0, e->args[0].value->type) + ", " + location(e->span) + "); })";
                case BMethod::contains: return view + "cx_str_contains(" + p + ", " + text_arg(0) + "); })";
                case BMethod::starts_with: return view + "cx_str_starts_with(" + p + ", " + text_arg(0) + "); })";
                case BMethod::ends_with: return view + "cx_str_ends_with(" + p + ", " + text_arg(0) + "); })";
                case BMethod::utf16_len: return view + "cx_str_utf16_len(" + p + "); })";
                case BMethod::interned: return view + "cx_string_interned(" + p + "); })";
                case BMethod::to_lower_root: case BMethod::to_upper_root: {
                    // Text that doesn't change comes back as it is, without a copy, when it's a
                    // literal's: a `str`, or a `String` that owns no memory.
                    std::string fn = e->bmethod == BMethod::to_lower_root ? "cx_case_lower(" : "cx_case_upper(";
                    if (!owned) return view + fn + p + ", 1); })";
                    if (is_part(recv)) return view + fn + p + ", 0); })";
                    return "({ cx_String " + p + " = " + expr(recv) + "; " + fn + "cx_sv(" + p + "), " + p + ".cap == 0); })";
                }
                case BMethod::find: case BMethod::find_last: {
                    std::string o = ctype(e->type), r = tmp();
                    std::string fn = e->bmethod == BMethod::find ? "cx_text_find(" : "cx_str_find_last(";
                    return view + "cx_usize " + r + " = " + fn + p + ", " + text_arg(0) + "); (" + o + "){ .v = " + r + ", .has = " + r +
                           " != CX_NOT_FOUND }; })";
                }
                // The parts are copies, or views of the text where the ownership pass saw a `let`
                // keeps them only to look at while the text stays as it is (CLX-293).
                case BMethod::text_trim: case BMethod::text_trim_start: case BMethod::text_trim_end: case BMethod::trim_prefix:
                case BMethod::trim_suffix:
                    return owned ? keep_part(e, part_view(e)) : part_view(e);
                case BMethod::split:
                    // Only as far as the parts the list's indexes reach, when that's all it's used
                    // for (CLX-309).
                    // A `let`'s, into the buffer on the stack declared with it (CLX-314).
                    if (e->parts->split_first && stack_parts_.first == e)
                        return string_list(view + "cx_text_split_into(" + p + ", " + text_arg(0) + ", " + std::to_string(e->parts->split_first) +
                                               ", " + (views_parts(e) ? "1" : "0") + ", " + stack_parts_.second + "); })",
                                           e->type);
                    if (e->parts->split_first)
                        return string_list(view + "cx_text_split_first(" + p + ", " + text_arg(0) + ", " + std::to_string(e->parts->split_first) +
                                               ", " + (views_parts(e) ? "1" : "0") + "); })",
                                           e->type);
                    return string_list(view + "cx_text_split(" + p + ", " + text_arg(0) + ", " + (views_parts(e) ? "1" : "0") + "); })",
                                       e->type);
                case BMethod::split_whitespace:
                    return string_list(view + "cx_text_split_whitespace(" + p + ", " + (views_parts(e) ? "1" : "0") + "); })", e->type);
                case BMethod::lines: return string_list(view + "cx_text_lines(" + p + ", " + (views_parts(e) ? "1" : "0") + "); })", e->type);
                case BMethod::split_once: {
                    std::string o = ctype(e->type), pair = ctype(e->type->elem), sep = tmp(), k = tmp();
                    std::string rest = "(cx_str){" + p + ".ptr + " + k + " + " + sep + ".len, " + p + ".len - " + k + " - " + sep + ".len}";
                    return InOrder() << view << "cx_str " << sep << " = " << text_arg(0) << "; cx_usize " << k << " = cx_text_find(" << p << ", " << sep << "); " <<
                           k << " == CX_NOT_FOUND ? (" << o << "){ .has = 0 } : (" << o << "){ .has = 1, .v = (" << pair << "){ .f0 = " <<
                           keep_part(e, "(cx_str){" + p + ".ptr, " + k + "}") << ", .f1 = " << keep_part(e, rest) << " } }; })";
                }
                case BMethod::text_replace: {
                    // The arguments are worked out in order, as Java works them out.
                    std::string a = tmp(), b = tmp();
                    return InOrder() << view << "cx_str " << a << " = " << text_arg(0) << "; cx_str " << b << " = " << text_arg(1) << "; cx_text_replace(" << p <<
                           ", " << a << ", " << b << ", " << location(e->span) << "); })";
                }
                case BMethod::repeat:
                    return view + "cx_text_repeat(" + p + ", " + arg(0, e->args[0].value->type) + ", " + location(e->span) + "); })";
                case BMethod::pad_start: case BMethod::pad_end: {
                    std::string w = tmp(), f = tmp();
                    return InOrder() << view << "cx_usize " << w << " = " << arg(0, e->args[0].value->type) << "; cx_rune " << f << " = " <<
                           arg(1, e->args[1].value->type) << "; cx_text_pad(" << p << ", " << w << ", " << f << ", " <<
                           (e->bmethod == BMethod::pad_start ? "1" : "0") << ", " << location(e->span) << "); })";
                }
                case BMethod::to_bytes: {
                    // A copy, which has a list's layout.
                    std::string r = tmp();
                    return view + "cx_String " + r + " = cx_string_from(" + p + "); (" + ctype(e->type) + "){ .ptr = (cx_u8*)" + r +
                           ".ptr, .len = " + r + ".len, .cap = " + r + ".cap }; })";
                }
                default: return "0";
            }
        }
        if (is_table(t)) return table_method(e);
        if (t->kind == TypeKind::deque) return deque_method(e);
        if (t->kind == TypeKind::slot_map) return slots_method(e);
        if (t->kind == TypeKind::handle) return "(" + expr(recv) + (e->bmethod == BMethod::handle_index ? ").index" : ").gen");
        if (t->heap) {
            switch (e->bmethod) {
                case BMethod::push: case BMethod::pop: case BMethod::peek: case BMethod::remove: case BMethod::remove_marked:
                    return heap_method(e);
                default: break;
            }
        }
        switch (e->bmethod) {
            case BMethod::list_map: case BMethod::list_filter: case BMethod::list_retain: case BMethod::list_any:
            case BMethod::list_all: case BMethod::list_count: case BMethod::list_find: case BMethod::list_position:
            case BMethod::sort_by: case BMethod::sort_by_key:
                return list_closure_method(e);
            default: break;
        }
        Type* et = t->elem;
        std::string l = ctype(t), el = ctype(et);
        std::string head;
        if ((e->bmethod == BMethod::push || e->bmethod == BMethod::insert || e->bmethod == BMethod::swap ||
             e->bmethod == BMethod::remove || e->bmethod == BMethod::swap_remove || e->bmethod == BMethod::reserve ||
             e->bmethod == BMethod::set_len || e->bmethod == BMethod::truncate) && through_memory(recv) && changes_receiver()) {
            std::vector<Operand> ops{{recv, t, Pass::mut_address}};
            for (const Arg& a : e->args) ops.push_back({a.value, a.value->type});
            std::string decls;
            saved = sequence(ops, decls, true);
            head = "({ " + decls + l + "* " + p + " = " + saved[0] + "; ";
        } else {
            head = "({ " + l + "* " + p + " = " + address_inside(recv) + "; ";
        }
        bool late = e->bmethod == BMethod::join && late_receiver(e, p, head);
        auto grow = [&](const std::string& extra) {
            if (t->arena_list) {
                return p + "->ptr = (" + el + "*)cx_arena_grow(" + p + "->arena, " + p + "->ptr, &" + p + "->cap, " + p + "->len, " +
                       extra + ", sizeof(" + el + "), _Alignof(" + el + "));";
            }
            return p + "->ptr = (" + el + "*)cx_grow(" + p + "->ptr, &" + p + "->cap, " + p + "->len, " + extra + ", sizeof(" + el +
                   "));";
        };
        auto drop_from = [&](const std::string& from) {
            if (is_copy(et)) return std::string();
            std::string i = tmp();
            return "for (cx_usize " + i + " = " + from + "; " + i + " < " + p + "->len; " + i + "++) " + drop_fn(et) + "(&" + p +
                   "->ptr[" + i + "]); ";
        };
        std::string i = tmp(), j = tmp(), v = tmp();
        auto index_at = [&](std::size_t k) { return location(e->args[k].value->span); };
        // The first argument, beside what's read of the list: worked out before that, into a
        // variable `first` declares, if it has an effect, which can change the list.
        std::string first;
        auto arg_first = [&](const std::string& c, const std::string& x) {
            if (!effects(e->args[0].value)) return x;
            std::string n = tmp();
            first = c + " " + n + " = " + x + "; ";
            return n;
        };
        // An array has the methods that keep the length, and its elements are `v`, `N` of them (CLX-142).
        bool array = t->kind == TypeKind::array;
        std::string n_text = array ? "((cx_usize)" + std::to_string(t->length) + ")" : "";
        std::string ptr = p + (array ? "->v" : "->ptr"), len = array ? n_text : p + "->len";
        if (array && (e->bmethod == BMethod::len || e->bmethod == BMethod::is_empty)) {
            std::string n = e->bmethod == BMethod::len ? n_text : "(" + n_text + " == 0)";
            return effects(recv) ? "((void)(" + expr(recv) + "), " + n + ")" : n;
        }
        switch (e->bmethod) {
            case BMethod::len: return "(" + expr(recv) + ").len";
            case BMethod::is_empty: return "((" + expr(recv) + ").len == 0)";
            case BMethod::capacity: return "(" + expr(recv) + ").cap";
            case BMethod::as_ptr:
                if (array) return "((" + el + " const*)(" + address(recv) + ")->v)";
                return "((" + el + " const*)(" + expr(recv) + ").ptr)";
            case BMethod::as_mut_ptr: return "(" + address(recv) + ")" + (array ? "->v" : "->ptr");
            case BMethod::set_len:
                return head + "cx_usize " + i + " = " + arg(0, e->args[0].value->type) + "; if (__builtin_expect(" + i + " > " + p +
                       "->cap, 0)) cx_panic_set_len(" + i + ", " + p + "->cap, " + index_at(0) + "); " + p + "->len = " + i + "; })";
            case BMethod::push:
                return head + el + " " + v + " = " + arg(0, et) + "; if (__builtin_expect(" + p + "->len >= " + p + "->cap, 0)) " + grow("1") + " " + p +
                       "->ptr[" + p + "->len++] = " + v + "; })";
            case BMethod::pop: {
                std::string o = ctype(e->type);
                return head + p + "->len ? " + opt_some_init(e->type, o, p + "->ptr[--" + p + "->len]") + " : (" + o + ")" + zeros(e->type) + "; })";
            }
            case BMethod::clear: return head + drop_from("0") + p + "->len = 0; })";
            case BMethod::extend: {
                // The list, then what's added, in order; one copy of the bytes for `Copy` elements. A
                // slice whose ends change the list it's of is made first, as a list.
                Expr* from = e->args[0].value;
                Type* at = from->type;
                Type* ft = from->kind == ExprKind::slice && !slice_moves(from) ? from->lhs->type : nullptr;
                if (ft && (ft->kind == TypeKind::list || ft->kind == TypeKind::array) && is_copy(et)) {
                    // `xs.extend(ys[a..b])`: the elements are copied from where they are, with the
                    // same bounds check a slice makes, and no list made of them first (CLX-308).
                    // Their address is read after the list grows, in case they're its own.
                    Expr* r = from->rhs;
                    std::vector<Operand> sops = {{recv, t, Pass::mut_address}, {from->lhs, ft, Pass::address}};
                    if (r->lhs) sops.push_back({r->lhs, r->lhs->type});
                    if (r->rhs) sops.push_back({r->rhs, r->rhs->type});
                    std::string decls, b = tmp(), lo = tmp(), end = tmp(), n = tmp();
                    std::vector<std::string> v = sequence(sops, decls);
                    if (r->rhs) v.back() = settled(r->rhs, v.back(), decls);
                    bool farr = ft->kind == TypeKind::array;
                    std::string flen = farr ? std::to_string(ft->length) : b + "->len";
                    return "({ " + decls + l + "* " + p + " = " + v[0] + "; const " + ctype(ft) + "* " + b + " = " + v[1] + "; cx_usize " +
                           lo + " = " + (r->lhs ? v[2] : std::string("0")) + "; cx_usize " + end + " = cx_slice_end(" + lo + ", " +
                           (r->rhs ? v.back() : flen) + ", " + (r->rhs && r->inclusive ? "1" : "0") + ", " + flen + ", " +
                           location(from->span) + "); cx_usize " + n + " = " + end + " - " + lo + "; if (" + n + ") { if (" + n + " > " +
                           p + "->cap - " + p + "->len) " + grow(n) + " __builtin_memcpy(" + p + "->ptr + " + p + "->len, " + b +
                           (farr ? "->v" : "->ptr") + " + " + lo + ", " + n + " * sizeof(" + el + ")); " + p + "->len += " + n + "; } })";
                }
                if (from->kind == ExprKind::call && from->call == CallKind::builtin_method && from->bmethod == BMethod::to_bytes) {
                    // `xs.extend(s.to_bytes())`: the text's bytes are copied from where they are, with
                    // no list made of them first.
                    Expr* text = from->callee->lhs;
                    std::string decls, b = tmp(), n = tmp();
                    std::vector<std::string> v = sequence({{recv, t, Pass::mut_address}, {text, text->type, Pass::text}}, decls);
                    return "({ " + decls + l + "* " + p + " = " + v[0] + "; cx_str " + b + " = " + v[1] + "; cx_usize " + n + " = " + b +
                           ".len; if (" + n + ") { if (" + n + " > " + p + "->cap - " + p + "->len) " + grow(n) + " __builtin_memcpy(" + p +
                           "->ptr + " + p + "->len, " + b + ".ptr, " + n + "); " + p + "->len += " + n + "; } })";
                }
                std::string decls, s = tmp(), n = tmp();
                std::vector<std::string> ops = sequence({{recv, t, Pass::mut_address}, {from, at, Pass::address}}, decls);
                std::string src = s + (at->kind == TypeKind::array ? "->v" : "->ptr");
                std::string out = "({ " + decls + l + "* " + p + " = " + ops[0] + "; const " + ctype(at) + "* " + s + " = " + ops[1] +
                                  "; cx_usize " + n + " = " + (at->kind == TypeKind::array ? std::to_string(at->length) : s + "->len") +
                                  "; if (" + n + ") { if (" + n + " > " + p + "->cap - " + p + "->len) " + grow(n) + " ";
                if (is_copy(et)) {
                    out += "__builtin_memcpy(" + p + "->ptr + " + p + "->len, " + src + ", " + n + " * sizeof(" + el + ")); ";
                } else {
                    out += "for (cx_usize " + i + " = 0; " + i + " < " + n + "; " + i + "++) " + p + "->ptr[" + p + "->len + " + i +
                           "] = " + copy_fn(et) + "(&" + src + "[" + i + "]); ";
                }
                return out + p + "->len += " + n + "; } })";
            }
            case BMethod::truncate:
                return InOrder() << head << "cx_usize " << i << " = " << arg(0, e->args[0].value->type) << "; if (" << i << " < " << p << "->len) { " <<
                       drop_from(i) << p << "->len = " << i << "; } })";
            case BMethod::reserve:
                return head + "cx_usize " + i + " = " + arg(0, e->args[0].value->type) + "; if (" + i + " > " + p + "->cap - " + p +
                       "->len) " + grow(i) + " })";
            case BMethod::insert:
                return InOrder() << head << "cx_usize " << i << " = " << arg(0, e->args[0].value->type) << "; " << el << " " << v << " = " << arg(1, et) <<
                       "; if (__builtin_expect(" << i << " > " << p << "->len, 0)) cx_panic_insert(" << i << ", " << p << "->len, " <<
                       index_at(0) << "); if (__builtin_expect(" << p << "->len >= " << p << "->cap, 0)) " << grow("1") << " __builtin_memmove(" << p << "->ptr + " <<
                       i << " + 1, " << p << "->ptr + " << i << ", (" << p << "->len - " << i <<
                       ") * sizeof(" << el << ")); " << p << "->ptr[" << i << "] = " << v << "; " << p << "->len++; })";
            case BMethod::remove: {
                std::string n = arg_first("cx_usize", arg(0, e->args[0].value->type));
                return head + first + "cx_usize " + i + " = cx_index(" + n + ", " + p + "->len, " +
                       index_at(0) + "); " + el + " " + v + " = " + p + "->ptr[" + i + "]; __builtin_memmove(" + p + "->ptr + " +
                       i + ", " + p + "->ptr + " + i + " + 1, (" + p + "->len - " + i + " - 1) * sizeof(" + el + ")); " + p +
                       "->len--; " + v + "; })";
            }
            case BMethod::swap_remove: {
                std::string n = arg_first("cx_usize", arg(0, e->args[0].value->type));
                return head + first + "cx_usize " + i + " = cx_index(" + n + ", " + p + "->len, " +
                       index_at(0) + "); " + el + " " + v + " = " + p + "->ptr[" + i + "]; " + p + "->ptr[" + i + "] = " + p +
                       "->ptr[--" + p + "->len]; " + v + "; })";
            }
            case BMethod::swap:
                // Both indexes are worked out before either is checked, as Java's `Collections.swap` does.
                return InOrder() << head << "cx_usize " << i << " = " << arg(0, e->args[0].value->type) << "; cx_usize " << j << " = " <<
                       arg(1, e->args[1].value->type) << "; if (__builtin_expect((" << i << " >= " << len << ") | (" << j << " >= " << len << "), 0)) { " <<
                       "(void)cx_index(" << i << ", " << len << ", " << index_at(0) << "); (void)cx_index(" << j << ", " << len << ", " << index_at(1) << "); } " <<
                       el << " " << v << " = " << ptr << "[" << i <<
                       "]; " << ptr << "[" << i << "] = " << ptr << "[" << j << "]; " << ptr << "[" << j << "] = " << v << "; })";
            case BMethod::sort: return head + sort_call(et, ptr, len, location(e->span)) + "; })";
            case BMethod::reverse: {
                // From both ends to the middle, each pair swapped once: 16 bytes at a time for
                // elements of 1, 2, 4 or 8 bytes (CLX-308), which C's `sizeof` decides.
                std::string size = "sizeof(" + el + ")";
                return head + "if (" + size + " == 1 || " + size + " == 2 || " + size + " == 4 || " + size + " == 8) cx_reverse_elems(" + ptr +
                       ", " + len + ", " + size + "); else { cx_usize " + i + " = 0, " + j + " = " + len + "; while (" + i + " + 1 < " + j +
                       ") { " + j + "--; " + el + " " + v + " = " + ptr + "[" + i + "]; " + ptr + "[" + i + "] = " + ptr + "[" + j + "]; " +
                       ptr + "[" + j + "] = " + v + "; " + i + "++; } } })";
            }
            case BMethod::join: {
                if (recv->kind == ExprKind::call && recv->call == CallKind::builtin_method &&
                    (recv->bmethod == BMethod::split || recv->bmethod == BMethod::lines || recv->bmethod == BMethod::split_whitespace)) {
                    return join_parts(e);
                }
                std::string sep = arg_first("cx_str", text_arg(0));
                return (late ? head : "({ const " + l + "* " + p + " = " + address(recv) + "; ") + first +
                       (et->kind == TypeKind::string ? "cx_text_join(" : "cx_text_join_str(") + ptr + ", " + len + ", " + sep +
                       ", " + location(e->span) + "); })";
            }
            case BMethod::to_list: {
                std::string r = tmp(), lt = ctype(e->type);
                if (array) {
                    // A copy of each element; one copy of the bytes for `Copy` elements. An array
                    // holds at least one.
                    std::string fill = is_copy(et) ? "__builtin_memcpy(" + r + ".ptr, " + ptr + ", " + len + " * sizeof(" + el + ")); "
                                                   : "for (cx_usize " + i + " = 0; " + i + " < " + len + "; " + i + "++) " + r + ".ptr[" +
                                                         i + "] = " + copy_fn(et) + "(&" + ptr + "[" + i + "]); ";
                    return "({ const " + l + "* " + p + " = " + address(recv) + "; " + lt + " " + r + " = { .ptr = (" + el +
                           "*)cx_alloc(" + len + " * sizeof(" + el + ")), .len = " + len + ", .cap = " + len + " }; " + fill + r + "; })";
                }
                return "({ const " + l + "* " + p + " = " + address(recv) + "; " + lt + " " + r + " = {0}; if (" + p + "->len) { " + r +
                       ".ptr = (" + el + "*)cx_alloc(" + p + "->len * sizeof(" + el + ")); " + r + ".len = " + r + ".cap = " + p +
                       "->len; __builtin_memcpy(" + r + ".ptr, " + p + "->ptr, " + p + "->len * sizeof(" + el + ")); } " + r + "; })";
            }
            case BMethod::contains: {
                std::string r = tmp(), decls;
                std::vector<std::string> ops = sequence({{recv, t, Pass::address}, {e->args[0].value, et}}, decls);
                return "({ " + decls + "const " + l + "* " + p + " = " + ops[0] + "; " + el + " " + v + " = " + ops[1] +
                       "; cx_bool " + r + " = 0; for (cx_usize " + i + " = 0; " + i + " < " + len + "; " + i + "++) if (" +
                       equal(et, ptr + "[" + i + "]", v, true) + ") { " + r + " = 1; break; } " + r + "; })";
            }
            case BMethod::list_sum: {
                std::string s = tmp(), look = "({ const " + l + "* " + p + " = " + address(recv) + "; ";
                if (et->kind != TypeKind::float_) {
                    // Integers wrap, as `+` does, and clang adds several at a time.
                    return look + el + " " + s + " = 0; for (cx_usize " + i + " = 0; " + i + " < " + len + "; " + i + "++) " + s +
                           " += " + ptr + "[" + i + "]; " + s + "; })";
                }
                // Neumaier's compensated sum, as Python's `sum` adds floats since 3.12: what each
                // addition rounds off is kept in `c` and added at the end, unless it isn't finite.
                std::string c = tmp(), x = tmp(), u = tmp(), abs = helper(et) == "f32" ? "__builtin_fabsf(" : "__builtin_fabs(";
                return look + el + " " + s + " = 0, " + c + " = 0; for (cx_usize " + i + " = 0; " + i + " < " + len + "; " + i +
                       "++) { " + el + " " + x + " = " + ptr + "[" + i + "]; " + el + " " + u + " = " + s + " + " + x + "; " + c +
                       " += " + abs + s + ") >= " + abs + x + ") ? (" + s + " - " + u + ") + " + x + " : (" + x + " - " + u + ") + " +
                       s + "; " + s + " = " + u + "; } if (" + c + " != 0 && __builtin_isfinite(" + c + ")) " + s + " += " + c +
                       "; " + s + "; })";
            }
            case BMethod::list_min: case BMethod::list_max: {
                bool most = e->bmethod == BMethod::list_max;
                std::string o = ctype(e->type), r = tmp(), b = tmp();
                std::string look = "({ const " + l + "* " + p + " = " + address(recv) + "; " + o + " " + r + " = " + zeros(e->type) + "; if (" + len + ") { ";
                std::string here = ptr + "[" + i + "]";
                if (et->kind == TypeKind::float_) {
                    // Java's `Math.min` and `Math.max` over them all: NaN if any is NaN, and `-0.0`
                    // less than `0.0`. Each float's bits, with a negative one's other bits flipped,
                    // order as an integer as the floats do, zeros included, so the loop is an
                    // integer `max` and an or of `x != x`, which clang does several at a time. A
                    // float `max` it won't, since that needs leave to reorder what NaN does.
                    bool wide = helper(et) == "f64";
                    std::string it = wide ? "cx_i64" : "cx_i32", mask = wide ? "0x7FFFFFFFFFFFFFFFll" : "0x7FFFFFFF";
                    std::string sh = wide ? "63" : "31", k = tmp(), x = tmp(), w = tmp(), nan = tmp();
                    auto key = [&](const std::string& bits) { return "(" + bits + " ^ ((" + bits + " >> " + sh + ") & " + mask + "))"; };
                    return look + it + " " + b + "; " + el + " " + x + " = " + ptr + "[0]; __builtin_memcpy(&" + b + ", &" + x + ", sizeof " +
                           b + "); " + b + " = " + key(b) + "; cx_bool " + nan + " = " + x + " != " + x + "; for (cx_usize " + i + " = 1; " +
                           i + " < " + len + "; " + i + "++) { " + el + " " + w + " = " + here + "; " + it + " " + k + "; __builtin_memcpy(&" +
                           k + ", &" + w + ", sizeof " + k + "); " + k + " = " + key(k) + "; " + b + " = " + k + (most ? " > " : " < ") + b +
                           " ? " + k + " : " + b + "; " + nan + " |= " + w + " != " + w + "; } " + b + " = " + key(b) +
                           "; __builtin_memcpy(&" + x + ", &" + b + ", sizeof " + x + "); " + r + ".v = " + nan + " ? (" + el +
                           ")__builtin_nan(\"\") : " + x + "; " + r + ".has = 1; } " + r + "; })";
                }
                if (scalar_order(et) && is_copy(et)) {
                    // Equal integers are the same integer, so the loop keeps the value, not where
                    // it was, and clang compares several at a time.
                    return look + el + " " + b + " = " + ptr + "[0]; for (cx_usize " + i + " = 1; " + i + " < " + len + "; " + i + "++) " +
                           b + " = " + here + (most ? " > " : " < ") + b + " ? " + here + " : " + b + "; " + r + ".v = " + b + "; " + r +
                           ".has = 1; } " + r + "; })";
                }
                // The first of the least or the greatest, as Python's `min` and `max` give it.
                std::string at = ptr + "[" + b + "]";
                std::string better = most ? less(et, at, here) : less(et, here, at);
                std::string take = is_copy(et) ? at : copy_fn(et) + "(&" + at + ")";
                return look + "cx_usize " + b + " = 0; for (cx_usize " + i + " = 1; " + i + " < " + len + "; " + i + "++) if (" + better +
                       ") " + b + " = " + i + "; " + r + ".v = " + take + "; " + opt_mark_has(e->type, r) + "} " + r + "; })";
            }
            default: return "0";
        }
    }

    std::string builtin(Expr* e) {
        std::string s, decls;
        switch (e->builtin) {
            case Builtin::print:
                print_parts(e->args[0].value, decls, s);
                return "({ " + decls + s + "})";
            case Builtin::println:
                if (!e->args.empty()) print_parts(e->args[0].value, decls, s);
                return "({ " + decls + s + "cx_print_newline(); })";
            case Builtin::eprint:
            case Builtin::eprintln:
                // The values are worked out before anything goes to standard error.
                if (!e->args.empty()) print_parts(e->args[0].value, decls, s);
                if (e->builtin == Builtin::eprintln) s += "cx_print_newline(); ";
                {
                    std::string was = tmp();
                    return "({ " + decls + "cx_out_to " + was + " = cx_err_begin(); " + s + "cx_err_end(" + was + "); })";
                }
            case Builtin::panic: {
                std::string lit;
                if (const_string_lit(e->args[0].value, lit) && lit.find('\0') == std::string::npos) {
                    return "cx_panic_text(" + location(e->span) + ", " + c_string_literal(lit) + ")";
                }
                print_parts(e->args[0].value, decls, s);
                return "({ " + decls + "cx_panic_begin(" + location(e->span) + "); " + s + "cx_panic_end(); })";
            }
            case Builtin::assert_: {
                // The message is worked out only when the assertion fails.
                if (e->args.size() == 1) {
                    return "({ if (__builtin_expect(!(" + expr(e->args[0].value) + "), 0)) cx_panic_text(" + location(e->span) +
                           ", \"assertion failed\"); })";
                }
                std::string lit;
                if (const_string_lit(e->args[1].value, lit) && lit.find('\0') == std::string::npos) {
                    return "({ if (__builtin_expect(!(" + expr(e->args[0].value) + "), 0)) cx_panic_text(" + location(e->span) +
                           ", " + c_string_literal("assertion failed: " + lit) + "); })";
                }
                s = "cx_print_str(" + str_const("assertion failed") + "); cx_print_str(" + str_const(": ") + "); ";
                print_parts(e->args[1].value, decls, s);
                return "({ if (__builtin_expect(!(" + expr(e->args[0].value) + "), 0)) { " + decls + "cx_panic_begin(" +
                       location(e->span) + "); " + s + "cx_panic_end(); } })";
            }
            case Builtin::caller:
                // std.core's `caller_from` reads the hidden parameter (CLX-175).
                if (uses_) uses_->add_fn(e->item);
                return std::string(e->item->c_name) + "(cx_caller_str(cx_caller))";
            case Builtin::addr_of:
                // CLX-717: the place's address, as C's `&`.
                return "((" + ctype(e->type) + ")" + address(e->args[0].value) + ")";
            case Builtin::null_ptr: return "((" + ctype(e->type) + ")0)";  // CLX-389
            case Builtin::embed:
            case Builtin::none: break;
        }
        return "0";
    }

    struct SharedEmit {
        std::unordered_map<std::uint32_t, std::string> abs_paths;
        std::unordered_map<const Item*, FnOut> fns;
        std::unordered_map<const Item*, ConstOut> consts;
        std::unordered_set<const Type*> shared_glue[gk_count];
        std::unordered_map<const void*, std::string> sort_by_bodies;
        std::mutex sort_by_mu;
        std::unordered_map<const Type*, std::string> compound_names;
        std::unordered_set<std::string> compound_used;
        std::map<std::pair<const Type*, const Type*>, std::unique_ptr<DynTable>> dyn_tables;
        std::unordered_set<std::string> dyn_names;
        std::mutex dyn_mu;
        bool parallel = false;
    };

    Emitter(const Program& prog, const Sources& sources, const Names& names, const EmitOptions& opt,
            std::unique_ptr<SharedEmit> owned)
        : Emitter(prog, sources, names, opt, *owned) {
        owned_shared_ = std::move(owned);
    }

    Emitter(const Program& prog, const Sources& sources, const Names& names, const EmitOptions& opt,
            SharedEmit& shared)
        : prog_(prog),
          sources_(sources),
          names_(names),
          opt_(opt),
          shared_(&shared),
          abs_paths_(shared.abs_paths),
          fns_(shared.fns),
          consts_(shared.consts),
          shared_glue_(shared.shared_glue),
          sort_by_bodies_(shared.sort_by_bodies),
          sort_by_mu_(shared.sort_by_mu),
          compound_names_(shared.compound_names),
          compound_used_(shared.compound_used),
          dyn_tables_(shared.dyn_tables),
          dyn_names_(shared.dyn_names),
          dyn_mu_(shared.dyn_mu),
          parallel_(shared.parallel) {
        for (const Module* m : prog_.modules) {
            const auto& parts = m->name.parts;
            if (parts.size() != 2 || text(parts[0]) != "std") continue;
            if (text(parts[1]) == "schedule") sched_ = true;
            if (text(parts[1]) == "build") build_id_ = true;
        }
    }

    const Program& prog_;
    const Sources& sources_;
    const Names& names_;
    EmitOptions opt_;
    bool sched_ = false;  // the program uses std.schedule
    bool lowering_ = false;  // for `lower`, whose C nothing compiles
    bool build_id_ = false;  // the program uses std.build
    std::unique_ptr<SharedEmit> owned_shared_;
    SharedEmit* shared_;
    std::string out_;
    int indent_ = 0;
    std::uint32_t tmp_ = 0;
    Item* fn_ = nullptr;
    bool in_par_body_ = false;  // emitting a `parallel for` body's own C function
    struct Copy {
        const Local* local;
        std::string name;                // the view's, which is the copy's pointer's
        std::vector<std::string> paths;  // its scalars, from `copied`
        bool live = false;               // the loop being emitted works on the copy
    };
    std::vector<Copy> copies_;  // the function's copied `mut` views, copied around each outer loop
    bool copying_ = false;      // emitting a loop that works on the copies, which are written back as it ends
    std::unordered_map<const Expr*, bool> on_stack_;  // the function's list literals (see `on_stack`)
    std::size_t stack_left_ = 0;                      // the room they have left on its stack
    std::optional<bool> makes_pointers_;              // see `makes_pointers`, once it's asked
    int loop_depth_ = 0;        // the loops around what's being emitted
    Span loop_span_{};          // compare a local's declaration with the innermost loop
    std::unordered_map<std::uint32_t, std::string>& abs_paths_;
    std::unordered_map<const Item*, FnOut>& fns_;
    std::unordered_map<const Item*, ConstOut>& consts_;
    Uses* uses_ = nullptr;  // where ctype and the rest note what's named, while emitting one function
    std::unordered_set<const Type*> printed_;     // the enums whose names the file being written prints
    std::unordered_set<const Type*> dropped_;     // the owning types the file being written drops
    std::unordered_set<const Type*> copied_;      // the owning types the file being written copies
    std::unordered_set<const Type*> tables_used_; // the map/set types whose table functions are called
    std::unordered_set<const Type*> heaps_used_;  // the heap types whose functions are called
    std::unordered_set<const Type*> slots_used_;  // the slot_map types whose functions are called
    std::unordered_set<const Type*> equated_;     // the types it compares with a function of their own
    std::unordered_set<const Type*> shown_;    // the types it prints with a function of their own
    std::unordered_set<const Type*> hashed_;   // the types its maps and sets hash with a function of their own
    std::unordered_set<const Type*> compared_; // the types it orders with a function of their own
    std::unordered_set<const Type*> (&shared_glue_)[gk_count];    // glue emitted once in shared units
    std::unordered_set<const Type*> own_glue_set_[gk_count];   // shared glue owned by the file being written
    std::vector<const Type*> sorted_;          // the element types of the lists it sorts
    std::vector<const void*> sort_bys_;        // the closures and function types its `sort_by` calls use
    std::unordered_map<const void*, std::string>& sort_by_bodies_;  // and their sorts, by `sort_by_fn`
    std::mutex& sort_by_mu_;
    std::unordered_map<const Type*, std::string>& compound_names_;
    static bool is_unsigned_int(const Type* t) {
        return t && t->kind == TypeKind::int_ && !t->is_signed;
    }

    static std::uint64_t unsigned_type_max(const Type* t) {
        if (t->is_usize) return 0xFFFFFFFFULL;  // conservative for both 32-bit and 64-bit usize
        return t->bits >= 64 ? UINT64_MAX : ((1ULL << t->bits) - 1ULL);
    }

    // Statically proves an unsigned expression's value is always in [0, out] with no overflow.
    bool expr_max_u64(const Expr* e, std::uint64_t& out) const {
        if (!e || !is_unsigned_int(e->type)) return false;
        if (e->has_bits) {
            out = e->const_bits;
            return true;
        }
        if (e->kind == ExprKind::name && e->ref == Ref::local && e->local) {
            auto it = local_max_.find(e->local);
            if (it != local_max_.end()) {
                out = it->second;
                return true;
            }
            return false;
        }
        if (e->kind == ExprKind::binary) {
            std::uint64_t ml = 0, mr = 0;
            std::uint64_t tmax = unsigned_type_max(e->type);
            switch (e->op) {
                case Op::bit_and: {
                    bool hl = expr_max_u64(e->lhs, ml), hr = expr_max_u64(e->rhs, mr);
                    if (hl && hr) { out = std::min(ml, mr); return true; }
                    if (hl) { out = ml; return true; }
                    if (hr) { out = mr; return true; }
                    return false;
                }
                case Op::bit_or:
                case Op::bit_xor: {
                    if (expr_max_u64(e->lhs, ml) && expr_max_u64(e->rhs, mr) && ml <= tmax && mr <= tmax - ml) {
                        out = ml + mr;
                        return true;
                    }
                    return false;
                }
                case Op::add: {
                    if (expr_max_u64(e->lhs, ml) && expr_max_u64(e->rhs, mr) && ml <= tmax && mr <= tmax - ml) {
                        out = ml + mr;
                        return true;
                    }
                    return false;
                }
                case Op::mul: {
                    if (expr_max_u64(e->lhs, ml) && expr_max_u64(e->rhs, mr)) {
                        if (ml == 0 || mr == 0) { out = 0; return true; }
                        if (ml <= tmax / mr) { out = ml * mr; return true; }
                    }
                    return false;
                }
                case Op::shl: {
                    unsigned w = e->type->is_usize ? 32u : e->type->bits;
                    if (expr_max_u64(e->lhs, ml) && e->rhs->has_bits && e->rhs->const_bits < w &&
                        ml <= (tmax >> e->rhs->const_bits)) {
                        out = ml << e->rhs->const_bits;
                        return true;
                    }
                    return false;
                }
                case Op::shr:
                case Op::ushr: {
                    unsigned w = e->type->is_usize ? 32u : e->type->bits;
                    if (e->rhs->has_bits && e->rhs->const_bits < w) {
                        if (expr_max_u64(e->lhs, ml)) {
                            out = ml >> e->rhs->const_bits;
                            return true;
                        }
                        if (!e->type->is_usize) {
                            out = tmax >> e->rhs->const_bits;
                            return true;
                        }
                    }
                    return false;
                }
                case Op::rem: {
                    if (e->rhs->has_bits && e->rhs->const_bits > 0) {
                        out = e->rhs->const_bits - 1;
                        return true;
                    }
                    return false;
                }
                case Op::div: {
                    if (e->rhs->has_bits && e->rhs->const_bits > 0 && expr_max_u64(e->lhs, ml)) {
                        out = ml / e->rhs->const_bits;
                        return true;
                    }
                    return false;
                }
                default: return false;
            }
        }
        if (e->kind == ExprKind::call) {
            if (e->call == CallKind::convert &&
                (e->conv == Conv::exact || e->conv == Conv::wrap || e->conv == Conv::saturate)) {
                const Expr* a = !e->ordered_args.empty() ? e->ordered_args[0] : (!e->args.empty() ? e->args[0].value : nullptr);
                if (a && is_unsigned_int(a->type)) {
                    std::uint64_t m = 0;
                    std::uint64_t tmax = unsigned_type_max(e->type);
                    if (expr_max_u64(a, m) && m <= tmax) {
                        out = m;
                        return true;
                    }
                    if (!a->type->is_usize && a->type->bits <= 16) {
                        std::uint64_t amax = (1ULL << a->type->bits) - 1ULL;
                        if (amax <= tmax) {
                            out = amax;
                            return true;
                        }
                    }
                }
                return false;
            }
            if (e->call == CallKind::prim_method && e->prim == PrimMethod::min) {
                const Expr* recv = e->callee ? e->callee->lhs : nullptr;
                const Expr* a = !e->ordered_args.empty() ? e->ordered_args[0] : (!e->args.empty() ? e->args[0].value : nullptr);
                std::uint64_t mr = 0, ma = 0;
                bool hr = expr_max_u64(recv, mr), ha = expr_max_u64(a, ma);
                if (hr && ha) { out = std::min(mr, ma); return true; }
                if (hr) { out = mr; return true; }
                if (ha) { out = ma; return true; }
            }
            return false;
        }
        if (e->kind == ExprKind::if_ && !e->parts->let_pattern && e->block && e->block->stmts.empty() && e->block->tail &&
            e->parts->else_ && e->parts->else_->kind == ExprKind::block && e->parts->else_->block && e->parts->else_->block->stmts.empty() &&
            e->parts->else_->block->tail) {
            std::uint64_t ml = 0, mr = 0;
            if (expr_max_u64(e->block->tail, ml) && expr_max_u64(e->parts->else_->block->tail, mr)) {
                out = std::max(ml, mr);
                return true;
            }
        }
        return false;
    }

    static const Local* len_call_owner(const Expr* e) {
        if (!e || e->kind != ExprKind::call || e->call != CallKind::builtin_method || e->bmethod != BMethod::len)
            return nullptr;
        const Expr* recv = e->callee ? e->callee->lhs : nullptr;
        if (!recv || (recv->kind != ExprKind::name && recv->kind != ExprKind::self) || recv->ref != Ref::local || !recv->local)
            return nullptr;
        if (!recv->type || recv->type->kind != TypeKind::list || recv->type->shared) return nullptr;
        return recv->local;
    }

    // Conservatively checks that a list local's length cannot change inside `b` (element writes like `a[i] = v` are allowed).
    static bool list_len_unmodified_in(const Block* b, const Local* target) {
        if (!b || !target || target->captured) return false;
        bool ok = true;
        auto check_expr = [&](auto&& self, const Expr* e) -> void {
            if (!e || !ok) return;
            if ((e->kind == ExprKind::name || e->kind == ExprKind::self) && e->local == target && e->moves) {
                ok = false;
                return;
            }
            if (e->kind == ExprKind::call) {
                if (e->call == CallKind::builtin_method && e->callee && e->callee->lhs) {
                    const Expr* recv = e->callee->lhs;
                    if ((recv->kind == ExprKind::name || recv->kind == ExprKind::self) && recv->local == target) {
                        switch (e->bmethod) {
                            case BMethod::len:
                            case BMethod::is_empty:
                            case BMethod::capacity:
                            case BMethod::get:
                            case BMethod::copy:
                            case BMethod::swap:
                            case BMethod::reverse:
                            case BMethod::sort:
                            case BMethod::sort_by:
                            case BMethod::sort_by_key:
                            case BMethod::contains:
                            case BMethod::list_sum:
                            case BMethod::list_min:
                            case BMethod::list_max:
                                break;
                            default:
                                ok = false;
                                return;
                        }
                    }
                }
                for (const Arg& a : e->args) {
                    if (a.is_mut && a.value) {
                        const Expr* r = a.value;
                        while (r->kind == ExprKind::field || r->kind == ExprKind::index || r->kind == ExprKind::unwrap) r = r->lhs;
                        if ((r->kind == ExprKind::name || r->kind == ExprKind::self) && r->local == target && a.value == r) {
                            ok = false;
                            return;
                        }
                    }
                }
                if (e->call == CallKind::method && e->callee && e->callee->lhs) {
                    const Expr* r = e->callee->lhs;
                    if ((r->kind == ExprKind::name || r->kind == ExprKind::self) && r->local == target) {
                        ok = false;
                        return;
                    }
                }
            }
            if (e->kind == ExprKind::closure) {
                ok = false;
                return;
            }
            self(self, e->lhs);
            self(self, e->rhs);
            self(self, e->callee);
            self(self, e->cond);
            self(self, e->parts->else_);
            self(self, e->parts->scrutinee);
            self(self, e->parts->repeat);
            self(self, e->parts->trailing);
            self(self, e->parts->body);
            for (const Arg& a : e->args) self(self, a.value);
            for (const Expr* x : e->parts->elems) self(self, x);
            for (const Expr* x : e->parts->interpolations) self(self, x);
            for (const MatchArm& arm : e->parts->arms) {
                self(self, arm.guard);
                self(self, arm.body);
            }
            if (e->block) {
                if (!list_len_unmodified_in(e->block, target)) ok = false;
            }
        };
        for (const Stmt* s : b->stmts) {
            if (!ok) return false;
            if (s->kind == StmtKind::assign && s->target) {
                // Reject reassigning `target` itself, allow `target[i] = v`
                if ((s->target->kind == ExprKind::name || s->target->kind == ExprKind::self) && s->target->local == target) {
                    return false;
                }
                check_expr(check_expr, s->target);
            }
            check_expr(check_expr, s->value);
            check_expr(check_expr, s->cond);
            check_expr(check_expr, s->else_);
            check_expr(check_expr, s->step);
            if (s->body && !list_len_unmodified_in(s->body, target)) return false;
            if (s->else_block && !list_len_unmodified_in(s->else_block, target)) return false;
        }
        check_expr(check_expr, b->tail);
        return ok;
    }

    struct AffineIndex {
        const Local* base = nullptr;  // optional loop-invariant unsigned local
        std::uint64_t scale = 0;      // multiplier on iv (0 = loop-invariant)
        std::uint64_t add_c = 0;      // non-negative constant offset
        std::uint64_t sub_c = 0;      // negative constant offset (only when scale == 1 && !base)
    };

    struct VersionedList {
        const Local* local = nullptr;
        std::string place_c;
        bool hoist_ptr = false;
    };

    struct VersionPlan {
        std::vector<std::string> guards;
        std::vector<VersionedList> lists;
        std::unordered_set<const Expr*> unchecked;
    };

    // Whether `b` is compact and contains no nested loops/matches/closures/items so versioning it
    // cannot duplicate C labels or bloat code size.
    static bool is_versionable_body(const Block* b) {
        if (!b) return false;
        std::size_t count = 0;
        bool ok = true;
        auto check_expr = [&](auto&& self, const Expr* e) -> void {
            if (!e || !ok) return;
            if (e->kind == ExprKind::loop || e->kind == ExprKind::closure || e->kind == ExprKind::match ||
                e->parts->loop_id != 0) {
                ok = false;
                return;
            }
            self(self, e->lhs);
            self(self, e->rhs);
            self(self, e->callee);
            self(self, e->cond);
            self(self, e->parts->else_);
            self(self, e->parts->scrutinee);
            self(self, e->parts->repeat);
            self(self, e->parts->trailing);
            self(self, e->parts->body);
            for (const Arg& a : e->args) self(self, a.value);
            for (const Expr* x : e->parts->elems) self(self, x);
            for (const Expr* x : e->parts->interpolations) self(self, x);
            for (const MatchArm& arm : e->parts->arms) {
                self(self, arm.guard);
                self(self, arm.body);
            }
            if (e->block) {
                for (const Stmt* st : e->block->stmts) {
                    if (!ok) return;
                    if (++count > 24 || st->kind == StmtKind::for_ || st->kind == StmtKind::while_ ||
                        st->kind == StmtKind::item || st->kind == StmtKind::checkout) {
                        ok = false;
                        return;
                    }
                    self(self, st->target);
                    self(self, st->value);
                    self(self, st->cond);
                    self(self, st->else_);
                    self(self, st->step);
                    if (st->body || st->else_block) {
                        ok = false;
                        return;
                    }
                }
                self(self, e->block->tail);
            }
        };
        for (const Stmt* st : b->stmts) {
            if (!ok) return false;
            if (++count > 24 || st->kind == StmtKind::for_ || st->kind == StmtKind::while_ ||
                st->kind == StmtKind::item || st->kind == StmtKind::checkout) {
                return false;
            }
            check_expr(check_expr, st->target);
            check_expr(check_expr, st->value);
            check_expr(check_expr, st->cond);
            check_expr(check_expr, st->else_);
            check_expr(check_expr, st->step);
            if (st->body || st->else_block) return false;
        }
        check_expr(check_expr, b->tail);
        return ok;
    }

    static void collect_body_locals(const Block* b, std::unordered_set<const Local*>& out) {
        if (!b) return;
        auto add_pat = [&](auto&& self, const Pattern* p) -> void {
            if (!p) return;
            if (p->local) out.insert(p->local);
            for (const Pattern* sub : p->elems) self(self, sub);
            for (const FieldPattern& fp : p->fields) self(self, fp.pattern);
        };
        auto walk_e = [&](auto&& self, const Expr* e) -> void {
            if (!e) return;
            if (e->parts->let_pattern) add_pat(add_pat, e->parts->let_pattern);
            if (e->parts->hidden) out.insert(e->parts->hidden);
            self(self, e->lhs);
            self(self, e->rhs);
            self(self, e->callee);
            self(self, e->cond);
            self(self, e->parts->else_);
            self(self, e->parts->scrutinee);
            self(self, e->parts->repeat);
            self(self, e->parts->trailing);
            self(self, e->parts->body);
            for (const Arg& a : e->args) self(self, a.value);
            for (const Expr* x : e->parts->elems) self(self, x);
            for (const Expr* x : e->parts->interpolations) self(self, x);
            for (const MatchArm& arm : e->parts->arms) {
                add_pat(add_pat, arm.pattern);
                self(self, arm.guard);
                self(self, arm.body);
            }
            if (e->block) collect_body_locals(e->block, out);
        };
        for (const Stmt* st : b->stmts) {
            if (st->local) out.insert(st->local);
            if (st->pattern) add_pat(add_pat, st->pattern);
            walk_e(walk_e, st->target);
            walk_e(walk_e, st->value);
            walk_e(walk_e, st->cond);
            walk_e(walk_e, st->else_);
            walk_e(walk_e, st->step);
        }
        walk_e(walk_e, b->tail);
    }

    bool match_affine_index(const Expr* e, const Local* iv, bool iv_signed,
                            const std::unordered_set<const Local*>& body_locals, AffineIndex& out) const {
        if (!e || !is_unsigned_int(e->type)) return false;
        const std::uint64_t max_const = 1048576ull;
        if (e->has_bits) {
            if (e->const_bits > max_const) return false;
            out = {nullptr, 0, e->const_bits, 0};
            return true;
        }
        if (e->kind == ExprKind::name && e->ref == Ref::local && e->local) {
            if (e->local == iv) {
                out = {nullptr, 1, 0, 0};
                return true;
            }
            const Local* l = e->local;
            if (!body_locals.count(l) && !l->is_var && !l->reassigned && !l->mutated &&
                l->mode != ParamMode::mut && !l->is_view && !aliases_.count(l) && is_unsigned_int(l->type)) {
                out = {l, 0, 0, 0};
                return true;
            }
            return false;
        }
        if (e->kind == ExprKind::call && e->call == CallKind::convert &&
            (e->conv == Conv::exact || e->conv == Conv::wrap)) {
            const Expr* a = !e->ordered_args.empty() ? e->ordered_args[0] : (!e->args.empty() ? e->args[0].value : nullptr);
            if (!a) return false;
            if (is_unsigned_int(a->type) && bits_of(a->type) <= bits_of(e->type)) {
                return match_affine_index(a, iv, iv_signed, body_locals, out);
            }
            // Allow `usize.wrap(i)` or `usize(i)` on a signed induction variable `i` (guarded by `lo >= 0`).
            if (iv_signed && a->kind == ExprKind::name && a->ref == Ref::local && a->local == iv &&
                bits_of(a->type) <= bits_of(e->type)) {
                out = {nullptr, 1, 0, 0};
                return true;
            }
            return false;
        }
        if (e->kind == ExprKind::binary) {
            if (e->op == Op::add) {
                AffineIndex a, b;
                if (!match_affine_index(e->lhs, iv, iv_signed, body_locals, a) ||
                    !match_affine_index(e->rhs, iv, iv_signed, body_locals, b)) return false;
                if (a.sub_c || b.sub_c) return false;
                if (a.base && b.base) return false;
                if (a.scale + b.scale > 4096 || a.add_c + b.add_c > max_const) return false;
                out = {a.base ? a.base : b.base, a.scale + b.scale, a.add_c + b.add_c, 0};
                return true;
            }
            if (e->op == Op::sub) {
                AffineIndex a;
                if (match_affine_index(e->lhs, iv, iv_signed, body_locals, a) && a.scale == 1 && !a.base && a.add_c == 0 &&
                    a.sub_c == 0 && e->rhs->has_bits && e->rhs->const_bits > 0 && e->rhs->const_bits <= max_const) {
                    out = {nullptr, 1, 0, e->rhs->const_bits};
                    return true;
                }
                return false;
            }
            if (e->op == Op::mul) {
                AffineIndex a;
                if (e->rhs->has_bits && e->rhs->const_bits >= 1 && e->rhs->const_bits <= 4096 &&
                    match_affine_index(e->lhs, iv, iv_signed, body_locals, a) && !a.base && a.scale == 1 && a.add_c == 0 && a.sub_c == 0) {
                    out = {nullptr, e->rhs->const_bits, 0, 0};
                    return true;
                }
                if (e->lhs->has_bits && e->lhs->const_bits >= 1 && e->lhs->const_bits <= 4096 &&
                    match_affine_index(e->rhs, iv, iv_signed, body_locals, a) && !a.base && a.scale == 1 && a.add_c == 0 && a.sub_c == 0) {
                    out = {nullptr, e->lhs->const_bits, 0, 0};
                    return true;
                }
                return false;
            }
            if (e->op == Op::shl) {
                AffineIndex a;
                if (e->rhs->has_bits && e->rhs->const_bits <= 12 &&
                    match_affine_index(e->lhs, iv, iv_signed, body_locals, a) && !a.base && a.scale == 1 && a.add_c == 0 && a.sub_c == 0) {
                    out = {nullptr, 1ull << e->rhs->const_bits, 0, 0};
                    return true;
                }
                return false;
            }
        }
        return false;
    }

    // Whether every mention of `target` in `b` is as the base of an expression in `unchecked`.
    static bool list_only_indexed_in(const Block* b, const Local* target,
                                     const std::unordered_set<const Expr*>& unchecked) {
        if (!b) return true;
        bool ok = true;
        auto walk = [&](auto&& self, const Expr* e) -> void {
            if (!e || !ok) return;
            if (e->kind == ExprKind::index && unchecked.count(e)) {
                // Skip `e->lhs` (the verified list access itself); still walk `e->rhs`.
                self(self, e->rhs);
                return;
            }
            if ((e->kind == ExprKind::name || e->kind == ExprKind::self) && e->ref == Ref::local && e->local == target) {
                ok = false;
                return;
            }
            self(self, e->lhs);
            self(self, e->rhs);
            self(self, e->callee);
            self(self, e->cond);
            self(self, e->parts->else_);
            self(self, e->parts->scrutinee);
            self(self, e->parts->repeat);
            self(self, e->parts->trailing);
            self(self, e->parts->body);
            for (const Arg& a : e->args) self(self, a.value);
            for (const Expr* x : e->parts->elems) self(self, x);
            for (const Expr* x : e->parts->interpolations) self(self, x);
            for (const MatchArm& arm : e->parts->arms) {
                self(self, arm.guard);
                self(self, arm.body);
            }
            if (e->block && !list_only_indexed_in(e->block, target, unchecked)) ok = false;
        };
        for (const Stmt* st : b->stmts) {
            if (!ok) return false;
            walk(walk, st->target);
            walk(walk, st->value);
            walk(walk, st->cond);
            walk(walk, st->else_);
            walk(walk, st->step);
        }
        walk(walk, b->tail);
        return ok;
    }

    VersionPlan plan_loop_versioning(const Block* b, const Local* iv, const Local* static_owner,
                                     const std::string& lo, const std::string& hi, bool iv_signed) {
        VersionPlan plan;
        std::unordered_set<const Local*> body_locals;
        collect_body_locals(b, body_locals);
        struct Req {
            const Local* list;
            std::string place_c;
            AffineIndex aff;
        };
        std::vector<Req> reqs;
        std::unordered_map<const Local*, bool> len_ok;
        std::unordered_map<const Local*, std::string> list_places;
        std::vector<const Local*> list_order;
        auto check_len = [&](const Local* l) {
            auto it = len_ok.find(l);
            if (it != len_ok.end()) return it->second;
            bool ok = !body_locals.count(l) && !l->addressed &&
                      ((!l->mutated && !l->reassigned && l->mode != ParamMode::mut) || list_len_unmodified_in(b, l));
            len_ok[l] = ok;
            return ok;
        };
        auto walk = [&](auto&& self, Expr* e) -> void {
            if (!e) return;
            if (e->kind == ExprKind::index && !e->box_value && !e->map_find && e->lhs->type &&
                e->lhs->type->kind == TypeKind::list && !e->lhs->type->shared &&
                (e->lhs->kind == ExprKind::name || e->lhs->kind == ExprKind::self) && e->lhs->ref == Ref::local &&
                e->lhs->local && is_place(e->lhs) && !place_has_effects(e->lhs) && !effects(e->rhs)) {
                const Local* l = e->lhs->local;
                AffineIndex aff;
                if (check_len(l) && match_affine_index(e->rhs, iv, iv_signed, body_locals, aff)) {
                    std::string pc = place(e->lhs);
                    if (list_places.emplace(l, pc).second) list_order.push_back(l);
                    plan.unchecked.insert(e);
                    // Skip guard only when already statically proven `i < l.len` with lo == 0.
                    bool already_safe = (!iv_signed && l == static_owner && !aff.base && aff.scale == 1 && aff.add_c == 0 && aff.sub_c == 0);
                    if (!already_safe) reqs.push_back({l, pc, aff});
                }
            }
            self(self, e->lhs);
            self(self, e->rhs);
            self(self, e->callee);
            self(self, e->cond);
            self(self, e->parts->else_);
            self(self, e->parts->scrutinee);
            self(self, e->parts->repeat);
            self(self, e->parts->trailing);
            self(self, e->parts->body);
            for (const Arg& a : e->args) self(self, a.value);
            for (Expr* x : e->parts->elems) self(self, x);
            for (Expr* x : e->parts->interpolations) self(self, x);
            for (const MatchArm& arm : e->parts->arms) {
                self(self, arm.guard);
                self(self, arm.body);
            }
            if (e->block) {
                for (Stmt* st : e->block->stmts) {
                    self(self, st->target);
                    self(self, st->value);
                    self(self, st->cond);
                    self(self, st->else_);
                    self(self, st->step);
                }
                self(self, e->block->tail);
            }
        };
        for (Stmt* st : b->stmts) {
            walk(walk, st->target);
            walk(walk, st->value);
            walk(walk, st->cond);
            walk(walk, st->else_);
            walk(walk, st->step);
        }
        walk(walk, b->tail);
        if (plan.unchecked.empty()) return plan;
        if (iv_signed) plan.guards.push_back("(" + lo + " >= 0)");

        // Deduplicate & subsume guards: for the same (list, base, scale, sub_c == 0), keep max add_c.
        struct GKey {
            const Local* list;
            const Local* base;
            std::uint64_t scale;
            std::uint64_t sub_c;
            bool operator<(const GKey& o) const {
                if (list != o.list) return list < o.list;
                if (base != o.base) return base < o.base;
                if (scale != o.scale) return scale < o.scale;
                return sub_c < o.sub_c;
            }
        };
        // In the order they're met: the map's is that of addresses, which differs from run to run.
        std::vector<std::pair<GKey, std::pair<std::string, std::uint64_t>>> merged;
        std::map<GKey, std::size_t> merged_at;
        for (const Req& r : reqs) {
            GKey k{r.list, r.aff.base, r.aff.scale, r.aff.sub_c};
            auto [it, is_new] = merged_at.emplace(k, merged.size());
            if (is_new) merged.emplace_back(k, std::make_pair(r.place_c, r.aff.add_c));
            else if (std::uint64_t& most = merged[it->second].second.second; r.aff.add_c > most) most = r.aff.add_c;
        }
        for (const auto& [k, val] : merged) {
            std::string len = "(" + val.first + ").len";
            std::uint64_t add_c = val.second;
            std::string add_s = "(cx_usize)" + std::to_string(add_c) + "ULL";
            if (k.scale == 0) {
                if (!k.base) {
                    plan.guards.push_back("(" + add_s + " < " + len + ")");
                } else {
                    std::string bs = "(cx_usize)" + local_name(k.base);
                    if (add_c == 0) plan.guards.push_back("(" + bs + " < " + len + ")");
                    else plan.guards.push_back("(" + bs + " <= " + len + " && " + add_s + " < " + len + " - " + bs + ")");
                }
            } else if (k.scale == 1 && !k.base && k.sub_c > 0) {
                std::string sub_s = "(cx_usize)" + std::to_string(k.sub_c) + "ULL";
                plan.guards.push_back("((cx_usize)" + lo + " >= " + sub_s + " && ((cx_usize)" + hi + " - " + sub_s + ") <= " + len + ")");
            } else if (k.scale == 1 && !k.base) {
                if (add_c == 0) plan.guards.push_back("((cx_usize)" + hi + " <= " + len + ")");
                else plan.guards.push_back("(" + add_s + " <= " + len + " && (cx_usize)" + hi + " <= " + len + " - " + add_s + ")");
            } else if (k.scale == 1 && k.base) {
                std::string bs = "(cx_usize)" + local_name(k.base);
                if (add_c == 0) plan.guards.push_back("(" + bs + " <= " + len + " && (cx_usize)" + hi + " <= " + len + " - " + bs + ")");
                else plan.guards.push_back("(" + bs + " <= " + len + " && " + add_s + " <= " + len + " - " + bs +
                                           " && (cx_usize)" + hi + " <= " + len + " - " + bs + " - " + add_s + ")");
            } else if (!k.base) {
                std::string ks = "(cx_usize)" + std::to_string(k.scale) + "ULL";
                plan.guards.push_back("(" + add_s + " < " + len + " && ((cx_usize)" + hi + " - 1) <= (" + len +
                                      " - 1 - " + add_s + ") / " + ks + ")");
            } else {
                std::string bs = "(cx_usize)" + local_name(k.base);
                std::string ks = "(cx_usize)" + std::to_string(k.scale) + "ULL";
                plan.guards.push_back("(" + bs + " <= " + len + " && " + add_s + " < " + len + " - " + bs +
                                      " && ((cx_usize)" + hi + " - 1) <= (" + len + " - " + bs + " - 1 - " + add_s + ") / " + ks + ")");
            }
        }
        bool any_hoist = false;
        for (const Local* l : list_order) {
            bool hp = list_only_indexed_in(b, l, plan.unchecked);
            if (hp) any_hoist = true;
            plan.lists.push_back({l, list_places[l], hp});
        }
        // If no guards and nothing to hoist, skip emitting a versioned block.
        if (plan.guards.empty() && !any_hoist) plan.unchecked.clear();
        return plan;
    }

    mutable std::unordered_map<const Local*, std::string> hidden_names_;
    std::unordered_map<const Local*, std::string> aliases_;
    std::unordered_map<const Local*, std::uint64_t> local_max_;
    std::unordered_map<const Local*, const Local*> len_of_;
    std::unordered_map<const Local*, const Local*> loop_bounded_by_;
    std::unordered_set<const Expr*> unchecked_indices_;
    std::unordered_map<const Local*, std::string> hoisted_list_ptrs_;
    std::uint32_t cont_suffix_loop_ = 0;
    std::string cont_suffix_;
    std::unordered_set<const Local*> placed_;  // those of `made_in_place`, which are declared already
    const Expr* again_ = nullptr;  // the call of the function itself being written as a jump to its start
    bool starts_again_ = false;    // whether the function has one
    std::unordered_map<const Expr*, std::string> held_indexes_;  // indexes already in a variable (`hold_indexes`)
    static constexpr std::uint32_t kNoFile = 0xFFFFFFFFu;
    std::string helpers_;  // the function's `parallel for` bodies so far
    // For `lower`: where the calls in the function being written come from, and the last note of each.
    std::unordered_map<std::string, std::vector<Lowered::Spot>>* spots_ = nullptr;
    std::unordered_map<std::string, std::size_t> noted_;
    std::vector<std::string> log_;
    std::size_t notes_ = 0;
    std::unordered_set<const Local*> par_pointers_;  // locals a `parallel for` body reaches through a pointer
    std::unordered_map<const Type*, const Type*> big_structs_;  // what `big_struct` found
    std::unordered_set<const Local*> handle_part_views_;
    std::uint32_t emitted_file_ = kNoFile;
    std::uint32_t emitted_line_ = 0;
    std::uint32_t want_file_ = kNoFile;
    std::uint32_t want_line_ = 0;
    bool line_files_mixed_ = false;
    std::vector<Frame> frames_;                                 // the statements being emitted, innermost last
    std::unordered_map<std::uint32_t, std::size_t> loop_frames_;  // a loop's id: how many frames are outside it
    std::pair<const Expr*, std::string> stack_parts_;           // a `let`'s split and the buffer for its parts (CLX-314)
    std::unordered_set<std::string>& compound_used_;
    std::map<std::pair<const Type*, const Type*>, std::unique_ptr<DynTable>>& dyn_tables_;  // by `dyn` and type
    std::unordered_set<std::string>& dyn_names_;
    std::mutex& dyn_mu_;
    bool& parallel_;
    mutable std::unordered_map<const Local*, std::vector<std::string>> copied_memo_;  // `copied`'s answers
};

}  // namespace

namespace {

std::string c_quote(std::string_view text) {
    std::string s = "\"";
    for (unsigned char c : text) {
        if (c == '\\') s += "\\\\";
        else if (c == '"') s += "\\\"";
        else if (c == '\n') s += "\\n";
        else if (c == '\r') s += "\\r";
        else if (c == '\t') s += "\\t";
        else if (c < 0x20 || c >= 0x7f) {
            char buf[8];
            std::snprintf(buf, sizeof buf, "\\%03o", c);
            s += buf;
        } else {
            s += static_cast<char>(c);
        }
    }
    return s + "\"";
}

// The plugin ABI's version: the descriptor's `abi_version`, the head in front of it, which
// std.plugin.file reads (CLX-662), and the generated header's CALX_PLUGIN_ABI_VERSION.
constexpr unsigned kPluginAbiVersion = 1;

// CLX-620: standalone C-ABI plugin metadata descriptor exported as `calx_plugin_info`.
// Safe to inspect before calling `calx_init()` so a host can verify `abi_version` and
// `trusted_required` before initializing the plugin runtime. CLX-623 added `fuel`, in what was
// reserved, and `bind`, at the end, which `struct_size` says is there: the runtime's
// `cx_plugin_take_host`, which a host calls with its runtime's table before `calx_init()`.
CFile emit_plugin_info_file(const Program& program, const EmitOptions& options) {
    std::string s = "// Generated by calx. Do not edit.\n#include \"calx_rt.h\"\n\n"
                    "typedef struct {\n"
                    "    const char* name;\n"
                    "    void* addr;\n"
                    "} cx_plugin_symbol;\n\n"
                    "typedef struct {\n"
                    "    cx_u32 abi_version;\n"
                    "    cx_u32 struct_size;\n"
                    "    cx_bool trusted_required;\n"
                    "    cx_bool fuel;\n"
                    "    cx_u8 reserved[6];\n"
                    "    const char* calx_version;\n"
                    "    const char* name;\n"
                    "    const char* version;\n"
                    "    cx_usize symbol_count;\n"
                    "    const cx_plugin_symbol* symbols;\n"
                    "    cx_i32 (*bind)(const void* host);\n"
                    "} cx_plugin_descriptor;\n\n"
                    "cx_i32 cx_plugin_take_host(const void* host);\n\n";
    for (std::size_t i = 0; i < program.c_exports.size(); i++) {
        s += "extern void cx_psym_" + std::to_string(i) + "(void) __asm__(CX_SYMBOL(" +
             c_quote(program.c_exports[i]->export_name) + "));\n";
    }
    if (!program.c_exports.empty()) {
        s += "\nstatic const cx_plugin_symbol cx_plugin_syms[] = {\n";
        for (std::size_t i = 0; i < program.c_exports.size(); i++) {
            s += "    {" + c_quote(program.c_exports[i]->export_name) + ", (void*)&cx_psym_" + std::to_string(i) + "},\n";
        }
        s += "};\n";
    }
    // CLX-662: the descriptor is the second half of one object whose first 32 bytes are its head,
    // as a tool reads it from the file without loading the library: a fixed 16-byte magic, then
    // the head's layout (1), abi_version, struct_size, trusted_required and fuel, little-endian
    // on every target, spelled out a byte at a time here. One object, whose address
    // `calx_plugin_info` gives away, so no linker or LTO can drop or split the head from it.
    // std.plugin.file reads it, and embedding.md documents it.
    const std::string trusted = program.uses_unsafe ? "1" : "0";
    const std::string fuel = options.fuel ? "1" : "0";
    const std::string abi = std::to_string(kPluginAbiVersion);
    std::string abi_bytes;
    for (unsigned shift = 0; shift < 32; shift += 8) {
        abi_bytes += (shift ? ", " : "") + std::to_string((kPluginAbiVersion >> shift) & 0xffu);
    }
    s += "\ntypedef struct {\n"
         "    cx_u8 head[32];\n"
         "    cx_plugin_descriptor desc;\n"
         "} cx_plugin_object;\n\n"
         "#define CX_PLUGIN_SIZE_BYTE(n) (cx_u8)((sizeof(cx_plugin_descriptor) >> (n)) & 0xffu)\n\n"
         "__attribute__((used)) static const cx_plugin_object cx_plugin_desc = {\n"
         "    {0x89, 0x43, 0x41, 0x4c, 0x58, 0x2d, 0x50, 0x4c, 0x55, 0x47, 0x49, 0x4e, 0x0d, 0x0a, 0x1a, 0x0a,\n"
         "     1, 0, 0, 0,\n"
         "     " + abi_bytes + ",\n"
         "     CX_PLUGIN_SIZE_BYTE(0), CX_PLUGIN_SIZE_BYTE(8), CX_PLUGIN_SIZE_BYTE(16), CX_PLUGIN_SIZE_BYTE(24),\n"
         "     " + trusted + ", " + fuel + ", 0, 0},\n"
         "    {\n"
         "    " + abi + "u,\n"
         "    (cx_u32)sizeof(cx_plugin_descriptor),\n"
         "    " + trusted + ",\n"
         "    " + fuel + ",\n"
         "    {0, 0, 0, 0, 0, 0},\n"
         "    " + c_quote(options.calx_version) + ",\n"
         "    " + c_quote(options.plugin_name) + ",\n"
         "    " + c_quote(options.plugin_version) + ",\n"
         "    " + std::to_string(program.c_exports.size()) + "u,\n"
         "    " + (program.c_exports.empty() ? std::string("0") : std::string("cx_plugin_syms")) + ",\n"
         "    cx_plugin_take_host\n"
         "    }\n"
         "};\n\n"
         "CX_EXPORT_C const cx_plugin_descriptor* calx_plugin_info(void) {\n"
         "    return &cx_plugin_desc.desc;\n"
         "}\n";
    return CFile{"__cx_plugin.c", std::move(s)};
}

// CLX-736: what every C-ABI library's runtime reads as the system loads it: the thunk that runs
// its `@on_load` function, which the main module's file defines beside it, and that function's
// name, for a panic in it, or null. Every such library has this file, since the runtime's object,
// which holds `calx_init` and so is linked whenever anything of the library's is, names
// `cx_on_load`, and that brings the function into a host's link from a static library with it.
CFile emit_on_load_file(const Program& program, const Names& names) {
    std::string s = "// Generated by calx. Do not edit.\n#include \"calx_rt.h\"\n\n";
    if (program.on_load) {
        s += "void cx_on_load_run(void* cx_p);\n"
             "void (*const cx_on_load)(void*) = cx_on_load_run;\n"
             "const char cx_on_load_name[] = " + c_quote(names.text(program.on_load->name)) + ";\n";
    } else {
        s += "void (*const cx_on_load)(void*) = 0;\nconst char cx_on_load_name[] = \"\";\n";
    }
    return CFile{"__cx_load.c", std::move(s)};
}

}  // namespace

struct Reach::Impl : Emitter {
    using Emitter::Emitter;
};

Reach::Reach(const Program& program, const Sources& sources, const Names& names, const EmitOptions& options)
    : impl_(std::make_unique<Impl>(program, sources, names, options)) {}

Reach::~Reach() = default;

const Reached& Reach::fn(const Item* f) {
    std::unique_ptr<Reached>& r = known_[f];
    if (!r) r = std::make_unique<Reached>(impl_->reach_fn(const_cast<Item*>(f)));
    return *r;
}

const Reached& Reach::constant(const Item* c) {
    std::unique_ptr<Reached>& r = known_[c];
    if (!r) r = std::make_unique<Reached>(impl_->reach_const(const_cast<Item*>(c)));
    return *r;
}

const Reached& Reach::type(const Type* t) {
    std::unique_ptr<Reached>& r = known_[t];
    if (!r) r = std::make_unique<Reached>(impl_->reach_type(t));
    return *r;
}

const Reached& Reach::shown(const Type* t) {
    std::unique_ptr<Reached>& r = known_shown_[t];
    if (!r) r = std::make_unique<Reached>(impl_->reach_shown(t));
    return *r;
}

const std::vector<Reach::Table>& Reach::tables() {
    if (!tables_) {
        tables_ = std::make_unique<std::vector<Table>>(
            impl_->reach_tables([&](const Item* f) { return known_.count(f) != 0; }));
    }
    return *tables_;
}

bool parts_are_views(const Expr* e) { return Emitter::gives_views(e); }

Lowered lower(const Program& program, const Sources& sources, const Names& names, const EmitOptions& options,
              const std::vector<Item*>& roots) {
    EmitOptions o = options;
    o.line_directives = false;
    o.release = false;  // where a function's last call of itself is written as a call
    Emitter e(program, sources, names, o);
    return e.lower(roots);
}

std::vector<CFile> emit_c(const Program& program, const Sources& sources, const Names& names, const EmitOptions& options,
                          IncrementalEmit* incr) {
    Emitter e(program, sources, names, options);
    std::vector<CFile> files = e.run(incr);
    if (incr && !incr->out_needs_full.empty()) return files;
    if (options.staticlib && !options.wasm32) {
        files.push_back(emit_on_load_file(program, names));
        if (incr) incr->out_unit_owner.push_back("__load__");
    }
    if (options.plugin) {
        files.push_back(emit_plugin_info_file(program, options));
        if (incr) incr->out_unit_owner.push_back("__plugin__");
    }
    return files;
}

namespace {

// C's own name for a type of a C function's: the fixed-width integers, `size_t`, `float`, `double`
// and `bool`, which are what calx_rt.h's are.
std::string c_base(const Type* t) {
    switch (t->kind) {
        case TypeKind::int_: return t->is_usize ? "size_t" : std::string(t->is_signed ? "int" : "uint") + std::to_string(t->bits) + "_t";
        case TypeKind::float_: return t->bits == 32 ? "float" : "double";
        case TypeKind::bool_: return "bool";
        case TypeKind::struct_: return t->item ? std::string(t->item->repr_name) : "void";
        default: return "void";
    }
}

// C's declaration of `name` as a `t`, or of a parameter without one when `name` is "": a pointer
// is `uint8_t* p` or `const uint8_t* p`, and an `extern "C" fn` is `void (*f)(uint8_t*)`.
std::string c_decl(const Type* t, const std::string& name) {
    auto join = [](const std::string& base, const std::string& d) {
        return d.empty() ? base : d[0] == '*' ? base + d : base + " " + d;
    };
    switch (t->kind) {
        case TypeKind::pointer: {
            const Type* e = t->elem;
            bool plain = e->kind == TypeKind::int_ || e->kind == TypeKind::float_ || e->kind == TypeKind::bool_ ||
                         e->kind == TypeKind::struct_;
            std::string rest = name.empty() ? "" : " " + name;
            if (plain) return (t->is_const ? "const " : "") + c_base(e) + "*" + rest;
            return c_decl(e, (t->is_const ? "const*" : "*") + rest);
        }
        case TypeKind::fn_: {
            std::string ps;
            for (std::size_t i = 0; i < t->elems.size(); i++) ps += (i ? ", " : "") + c_decl(t->elems[i], "");
            return c_decl(t->elem, "(*" + name + ")(" + (ps.empty() ? std::string("void") : ps) + ")");
        }
        case TypeKind::array: return c_decl(t->elem, name + "[" + std::to_string(t->length) + "]");
        default: return join(c_base(t), name);
    }
}

// The types and the constants a header has, whose names no field or parameter in it can have too.
std::unordered_set<std::string> header_names(const Program& program, const Names& names) {
    std::unordered_set<std::string> all = {"calx_panic", "calx_host", "calx_host_call", "calx_host_panic", "calx_host_trace_segment",
                                           "calx_plugin_symbol", "calx_plugin_descriptor"};
    for (const Item* it : program.c_structs) all.emplace(it->repr_name);
    for (const Item* it : program.c_enums) {
        all.emplace(it->repr_name);
        for (const VariantDecl& v : it->variants) all.insert(c_constant(it->repr_name) + "_" + c_constant(names.text(v.name)));
    }
    return all;
}

// The names in C of a struct's fields, or of a function's parameters: their own, but for those that
// already are something else there, which get a `_`, or as many as it takes.
std::vector<std::string> c_members(const std::vector<std::string>& own, const std::unordered_set<std::string>& taken) {
    std::unordered_set<std::string> used(own.begin(), own.end());
    std::vector<std::string> out;
    for (std::size_t i = 0; i < own.size(); i++) {
        std::string n = own[i];
        if (std::find(own.begin(), own.begin() + static_cast<std::ptrdiff_t>(i), n) != own.begin() + static_cast<std::ptrdiff_t>(i)) {
            n = "cx_p" + std::to_string(i);  // another `_`
            while (taken.count(n) || !used.insert(n).second) n += "_";
        } else if ((c_word_kind(n) != CWord::none && n != "main") || taken.count(n)) {
            do n += "_";
            while (taken.count(n) || !used.insert(n).second);
        }
        out.push_back(std::move(n));
    }
    return out;
}

// `///` lines above a declaration in the header.
void header_doc(std::string& s, std::string_view doc, const char* indent) {
    if (doc.empty()) return;
    std::size_t at = 0;
    while (at <= doc.size()) {
        std::size_t end = doc.find('\n', at);
        if (end == std::string_view::npos) end = doc.size();
        std::string_view line = doc.substr(at, end - at);
        s += indent;
        // C joins a line that ends in `\` to the next, comment or not, and takes `??/` for one.
        bool joins = !line.empty() && (line.back() == '\\' || (line.size() > 2 && line.substr(line.size() - 3) == "?\?/"));
        s += line.empty() ? "///\n" : "/// " + std::string(line) + (joins ? ".\n" : "\n");
        at = end + 1;
    }
}

// `bits` as a constant of the type `t` in C, which a `#if` can use too.
std::string c_number(const Type* t, std::uint64_t bits) {
    bool wide = t->bits == 64;
    if (!t->is_signed) return std::to_string(bits) + (wide ? "ull" : t->bits == 32 ? "u" : "");
    std::int64_t v = static_cast<std::int64_t>(bits);
    if (v >= 0) return std::to_string(v) + (wide ? "ll" : "");
    // C reads `-n` as `n` with its sign changed, and there's no `n` for the lowest.
    bool lowest = v == INT64_MIN || (t->bits == 32 && v == INT32_MIN);
    return "(" + std::to_string(lowest ? v + 1 : v) + (wide ? "ll" : "") + (lowest ? " - 1)" : ")");
}

// The start of the types every library's header has: a C file that includes two headers gets them
// from the first. `revision` goes up when one of `types` changes, since a library that fills in a
// field the other's types don't have, or the other way round, can't share them.
std::string shared_types(const char* guard, int revision, const std::string& types) {
    std::string r = std::to_string(revision), g(guard);
    return "#ifndef " + g + "\n#define " + g + " " + r + "\n\n" + types + "\n#elif " + g + " != " + r +
           "\n#error \"the headers of two Calx libraries made by different versions of Calx can't be in one file\"\n#endif\n\n";
}

// The `@repr(c)` enums: a type of the enum's width, which a compiler's own `enum` doesn't promise,
// and a constant for each variant.
void header_enums(std::string& s, const Program& program, const Names& names) {
    for (const Item* it : program.c_enums) {
        std::string n(it->repr_name), prefix = c_constant(n) + "_";
        const Type* t = it->declared->repr;
        s += "\n";
        header_doc(s, it->doc, "");
        s += "typedef " + c_base(t) + " " + n + ";\n";
        for (const VariantDecl& v : it->variants) {
            header_doc(s, v.doc, "");
            s += "#define " + prefix + c_constant(names.text(v.name)) + " " + c_number(t, v.tag) + "\n";
        }
    }
}

// The structs the exported functions point at, and a check that the host's compiler lays each out as
// the library did, which a `#pragma pack` around the header would change.
void header_structs(std::string& s, const Program& program, const Names& names, const std::string& guard,
                    const std::unordered_set<std::string>& taken) {
    if (program.c_structs.empty()) return;
    // C99 has no alignment operator. A byte before the struct makes its alignment visible as an offset.
    std::string check = guard + "_LAYOUT", align = guard + "_ALIGN";
    s += "\n/* Stops the compile if this compiler lays a struct below out otherwise than the library does. */\n"
         "#if defined(__cplusplus)\n#define " + check + "(ok, what) static_assert(ok, what)\n"
         "#define " + align + "(t, a, what) " + check + "(alignof(t) == a, what)\n"
         "#elif defined(__STDC_VERSION__) && __STDC_VERSION__ >= 201112L\n#define " + check + "(ok, what) _Static_assert(ok, what)\n"
         "#define " + align + "(t, a, what) " + check + "(_Alignof(t) == a, what)\n"
         "#else\n#define " + check + "(ok, what) extern char calx_layout_check[(ok) ? 1 : -1]\n"
         "#define " + align + "(t, a, what) struct calx_align_##t { char calx_pad; t calx_value; }; "
         "extern char calx_align_check_##t[(offsetof(struct calx_align_##t, calx_value) == a) ? 1 : -1]\n#endif\n\n";
    for (const Item* it : program.c_structs) {
        std::string n(it->repr_name);
        s += std::string(it->c_union ? "typedef union " : "typedef struct ") + n + " " + n + ";\n";
    }
    for (const Item* it : program.c_structs) {
        std::string n(it->repr_name);
        CLayout l = c_layout(it->declared, 8);
        s += "\n";
        header_doc(s, it->doc, "");
        s += (it->c_union ? "union " : "struct ") + n + " {\n";
        std::vector<std::string> fields;
        for (const FieldDecl& f : it->fields) fields.emplace_back(names.text(f.name));
        fields = c_members(fields, taken);
        for (std::size_t i = 0; i < fields.size(); i++) {
            header_doc(s, it->fields[i].doc, "    ");
            s += "    " + c_decl(it->fields[i].resolved, fields[i]) + ";\n";
        }
        s += "};\n" + check + "(sizeof(" + n + ") == " + std::to_string(l.size) + ", \"" + n + " has another size here\");\n";
        s += align + "(" + n + ", " + std::to_string(l.align) + ", \"" + n + " has another alignment here\");\n";
        for (std::size_t i = 0; i < l.offsets.size(); i++) {
            s += check + "(offsetof(" + n + ", " + fields[i] + ") == " + std::to_string(l.offsets[i]) + ", \"" + n + "." + fields[i] +
                 " is elsewhere here\");\n";
        }
    }
}

}  // namespace

CLayout c_layout(const Type* t, std::uint64_t pointer_bytes) {
    CLayout l;
    auto of = [&](std::uint64_t n) {
        l.size = n;
        l.align = n;
        return l;
    };
    switch (t->kind) {
        case TypeKind::bool_: return of(1);
        case TypeKind::int_: return of(t->is_usize ? pointer_bytes : t->bits / 8);
        case TypeKind::float_: return of(t->bits / 8);
        case TypeKind::pointer: case TypeKind::fn_: return of(pointer_bytes);
        case TypeKind::array: {
            CLayout e = c_layout(t->elem, pointer_bytes);
            l.size = e.size * t->length;
            l.align = e.align;
            return l;
        }
        case TypeKind::struct_: {
            for (const FieldDecl& f : t->item->fields) {
                CLayout e = c_layout(f.resolved, pointer_bytes);
                if (t->item->c_union) {
                    l.offsets.push_back(0);
                    l.size = std::max(l.size, e.size);
                    l.align = std::max(l.align, e.align);
                    continue;
                }
                l.size = (l.size + e.align - 1) / e.align * e.align;
                l.offsets.push_back(l.size);
                l.size += e.size;
                l.align = std::max(l.align, e.align);
            }
            l.size = (l.size + l.align - 1) / l.align * l.align;
            return l;
        }
        default: return l;
    }
}

std::string c_header(const Program& program, const Names& names, const std::string& name, CHeaderKind kind) {
    std::string guard = "CALX_";
    for (char c : name) guard += std::isalnum(static_cast<unsigned char>(c)) ? static_cast<char>(std::toupper(static_cast<unsigned char>(c))) : '_';
    guard += "_H";
    std::string intro;
    // CLX-736: a library with an `@on_load` function starts itself as it's loaded.
    std::string on_load = program.on_load ? std::string(names.text(program.on_load->name)) : std::string();
    if (kind == CHeaderKind::staticlib) {
        intro =
            "/* " + name + ".h: the C functions of the Calx static library " + name + ", which `calx build --staticlib` made.\n"
            " * It's made again with the library, so edits to it don't last.\n"
            " *\n" +
            (on_load.empty()
                 ? " * The host calls calx_init() before anything else in the library, and calx_shutdown() after the\n"
                   " * last call, once the threads the library started have stopped. In between, any thread can call\n"
                   " * these functions, one the library started or one it didn't. A call before calx_init() or after\n"
                   " * calx_shutdown() ends the process, saying so.\n"
                 : " * The library starts itself as it's loaded, before the host's main, and runs " + on_load + ", its\n"
                   " * @on_load function, so the host needn't call calx_init(), which does nothing while it runs.\n"
                   " * Any thread can call these functions, one the library started or one it didn't. The host can\n"
                   " * call calx_shutdown() after the last call, once the threads the library started have stopped;\n"
                   " * a call after that ends the process, saying so, until calx_init() starts the library again,\n"
                   " * which doesn't run " + on_load + " again. What the library printed is written out by then, or as\n"
                   " * the process exits. A host that calls nothing in the library links all of it, as nothing else\n"
                   " * brings it in: with -Wl,--whole-archive on Linux, -Wl,-force_load on macOS and iOS, or\n"
                   " * /WHOLEARCHIVE on Windows.\n") +
            " *\n"
            " * A panic in the library doesn't end the process: the call it happened in returns, with the value\n"
            " * its `on_panic` gives or else 0, false or NULL, and the host hears of it through calx_on_panic()\n"
            " * and calx_panicked(). The library has stopped then, and every later call into it returns the\n"
            " * same way at once, until calx_shutdown() and calx_init() start it again.\n"
            " *\n"
            " * Link it on Windows with Visual Studio's linker, as Rust's MSVC target does, and the DLL C\n"
            " * runtime (/MD); it names the system libraries it needs itself. On Linux, add -lm -lpthread -ldl;\n"
            " * on macOS and iOS, nothing more. */\n";
    } else if (kind == CHeaderKind::cdylib) {
        intro =
            "/* " + name + ".h: the C functions of the Calx shared library " + name + ", which `calx build --cdylib` made.\n"
            " * It's made again with the library, so edits to it don't last.\n"
            " *\n"
            " * Open the library at run time with dlopen, LoadLibrary or std.c.CLibrary, or link against it\n"
            " * (" + name + ".lib on Windows, -l" + name + " on Linux and macOS). " +
            (on_load.empty()
                 ? "Call calx_init() before\n"
                   " * anything else in the library, and calx_shutdown() after the last call, once any threads the\n"
                   " * library started have stopped.\n"
                 : "The library starts itself\n"
                   " * as it's loaded and runs " + on_load + ", its @on_load function, so calling calx_init() does\n"
                   " * nothing while it runs. Call calx_shutdown() after the last call, once any threads the library\n"
                   " * started have stopped; calx_init() then starts it again, which doesn't run " + on_load + " again.\n"
                   " * What the library printed is written out by then, or as it's unloaded or the process exits.\n") +
            " *\n"
            " * A panic in the library doesn't end the process: the call it happened in returns, with the value\n"
            " * its `on_panic` gives or else 0, false or NULL, and the host hears of it through calx_on_panic()\n"
            " * and calx_panicked(). The library has stopped then, and every later call into it returns the\n"
            " * same way at once, until calx_shutdown() and calx_init() start it again. */\n";
    } else {
        intro =
            "/* " + name + ".h: the C functions of the Calx plugin " + name + ", which `calx build --plugin` made.\n"
            " * It's made again with the plugin, so edits to it don't last.\n"
            " *\n"
            " * Call calx_plugin_info() first, before calx_init(), to inspect abi_version, trusted_required\n"
            " * and the exported symbol table. If the plugin is accepted, call calx_init() before calling any\n"
            " * exported function, and calx_shutdown() after the last call.\n"
            " *\n"
            " * The plugin counts a tick at each turn of a loop and each function it enters (--fuel). A Calx\n"
            " * host binds it with std.plugin's bind() before calx_init(), and its calls inside the host's\n"
            " * std.plugin calls then use the host's fuel, stack floor, heap and panics. Another host can\n"
            " * give it a calx_host table of its own through the descriptor's bind (see calx_host below).\n"
            " *\n"
            " * A panic in the plugin doesn't end the process: the call it happened in returns, with the value\n"
            " * its `on_panic` gives or else 0, false or NULL, and the host hears of it through calx_on_panic()\n"
            " * and calx_panicked(). The plugin has stopped then, and every later call into it returns the\n"
            " * same way at once, until calx_shutdown() and calx_init() start it again. A panic a bound host's\n"
            " * take_panic takes goes to the host instead, and the plugin goes on. */\n";
    }
    std::string s = intro +
        "#ifndef " + guard + "\n#define " + guard + "\n\n#include <stdbool.h>\n#include <stddef.h>\n#include <stdint.h>\n\n"
        "#ifdef __cplusplus\nextern \"C\" {\n#endif\n\n";
    if (kind == CHeaderKind::plugin) {
        s += shared_types("CALX_PLUGIN_TYPES", 1,
             "#define CALX_PLUGIN_ABI_VERSION " + std::to_string(kPluginAbiVersion) + "u\n"
             "#define CALX_HOST_ABI_VERSION 1u\n\n"
             "/* One C-ABI symbol exported by the plugin. */\n"
             "typedef struct calx_plugin_symbol {\n"
             "    const char* name;\n"
             "    void* addr;\n"
             "} calx_plugin_symbol;\n\n"
             "/* What the host's thread has as a call into the plugin starts, which calx_host's enter fills in.\n"
             " * The plugin sets abandon before calling enter; a host that jumps past an active call (such as\n"
             " * from a signal handler or a callback that panics) calls it to put the plugin's state back. */\n"
             "typedef struct calx_host_call {\n"
             "    int64_t fuel;          /* the ticks it has left, INT64_MAX for no budget */\n"
             "    int64_t fuel_given;    /* the budget they're from, or -1 for no budget (the counter never stops it) */\n"
             "    uintptr_t stack_floor; /* no Calx function starts below this address, or 0 */\n"
             "    uintptr_t heap_lo;     /* the host's plugin heaps are the heap_span bytes from heap_lo */\n"
             "    size_t heap_span;\n"
             "    size_t heap_limit;     /* the bytes the heap holds at most */\n"
             "    bool heap;             /* the call is in a heap of the host's: allocate with heap_alloc */\n"
             "    bool catching;         /* take_panic takes a panic */\n"
             "    void (*abandon)(void); /* set by the plugin before enter; call if unwinding past the call */\n"
             "} calx_host_call;\n\n"
             "/* One frame of the context std.panic's push_context gave the plugin's thread. */\n"
             "typedef struct calx_host_frame {\n"
             "    const uint8_t* text;\n"
             "    size_t len;\n"
             "    uint32_t values;\n"
             "    int64_t value[4];\n"
             "} calx_host_frame;\n\n"
             "/* A panic in the plugin, for take_panic, which copies what it keeps. */\n"
             "typedef struct calx_host_panic {\n"
             "    const char* location;\n"
             "    const char* message;\n"
             "    const char* trace;              /* the plugin's Calx frames, innermost first, a line each */\n"
             "    const calx_host_frame* context; /* innermost first */\n"
             "    uint32_t context_count, context_more;\n"
             "    uint32_t out_of_fuel;           /* the host's budget ran out, at \"<budget>\" */\n"
             "} calx_host_panic;\n\n"
             "/* One captured segment of raw return addresses from a plugin panic, symbolized lazily by a\n"
             " * Calx host only if Panic.trace is read. Valid only during take_panic_frames, when\n"
             " * panic->trace is empty. Non-Calx hosts should leave take_panic_frames NULL. */\n"
             "typedef struct calx_host_trace_segment {\n"
             "    void* const* frames;\n"
             "    uint32_t count;\n"
             "    int32_t mode;   /* 0: all frames, 1: parallel chunk, 2: outermost parallel caller, 3: nested parallel caller */\n"
             "    int32_t ending; /* for mode 3, 1-based nested inner parallel loop count on this thread; 0 otherwise */\n"
             "} calx_host_trace_segment;\n\n"
             "/* A host's runtime, as the plugin calls it on every call once it's bound. enter and spend give\n"
             " * each call the host thread's fuel and take back what it spent. heap_alloc, heap_free and\n"
             " * heap_realloc are used inside the host's heap (call->heap); heap_alloc and heap_realloc give\n"
             " * NULL for a block the heap can't hold, when the plugin panics. take_panic gives false, or true\n"
             " * when the host keeps the panic, and then raise jumps back into the host and doesn't return. */\n"
             "typedef struct calx_host {\n"
             "    uint32_t abi_version; /* CALX_HOST_ABI_VERSION */\n"
             "    uint32_t struct_size; /* sizeof(calx_host) */\n"
             "    void (*enter)(calx_host_call* call);\n"
             "    void (*spend)(int64_t ticks);\n"
             "    void* (*heap_alloc)(size_t n);\n"
             "    void (*heap_free)(void* p, size_t n);\n"
             "    void* (*heap_realloc)(void* p, size_t old, size_t n, size_t keep);\n"
             "    bool (*take_panic)(const calx_host_panic* panic);\n"
             "    void (*raise)(void);\n"
             "    /* Optional: set once during load (0), test presence (1), read (2). */\n"
             "    int64_t (*registration)(uint32_t op, uint32_t index, int64_t value);\n"
             "    void (*meter)(int64_t* fuel); /* optional: plugin counter until spend or abandon */\n"
             "    void (*scope)(const int64_t* reserved_ticks, const int64_t* budget);\n"
             "    /* Optional: takes a panic with raw return-address segments instead of a symbolized trace. */\n"
             "    bool (*take_panic_frames)(const calx_host_panic* panic, const calx_host_trace_segment* segments,\n"
             "                              uint32_t segment_count);\n"
             "    /* Optional: a flag valid for the duration of this call, or NULL. Write it atomically. */\n"
             "    const uint32_t* (*interrupt)(void);\n"
             "    /* Optional: two uint64_t cells, replay target (zero for live) and stopped poll. */\n"
             "    uint64_t* (*interrupt_position)(void);\n"
             "    /* Optional: two uint64_t timing cells, with monotonic nanoseconds. */\n"
             "    uint64_t* (*interrupt_timing)(void);\n"
             "} calx_host;\n\n"
             "/* Static metadata stamped into the plugin binary by `calx build --plugin`. */\n"
             "typedef struct calx_plugin_descriptor {\n"
             "    uint32_t abi_version;\n"
             "    uint32_t struct_size;\n"
             "    bool trusted_required;\n"
             "    bool fuel;             /* it counts ticks, against a bound host's fuel */\n"
             "    uint8_t reserved[6];\n"
             "    const char* calx_version;\n"
             "    const char* name;\n"
             "    const char* version;\n"
             "    size_t symbol_count;\n"
             "    const calx_plugin_symbol* symbols;\n"
             "    /* Binds the plugin to `host`, or unbinds it for NULL, before calx_init(): 1 if it did, 0 if\n"
             "     * the plugin is running, -1 if it can't use the table. There when struct_size covers it. */\n"
             "    int32_t (*bind)(const calx_host* host);\n"
             "} calx_plugin_descriptor;\n");
        s += "/* Returns the plugin's descriptor. Safe to call before calx_init(). */\n"
             "const calx_plugin_descriptor* calx_plugin_info(void);\n\n";
    }
    s +=
        "/* Starts the library's runtime. Calling it again while it runs does nothing; after calx_shutdown(),\n"
        " * it starts it again. */\n"
        "void calx_init(void);\n\n"
        "/* Ends it: what the library printed is written out, and its threads still waiting on a queue are\n"
        " * woken and told it has stopped. It returns 101 if a panic had stopped the library. Otherwise a\n"
        " * debug build of the library checks that everything it allocated was freed, and returns 102 if\n"
        " * not, having said so; and it returns 0. */\n"
        "int calx_shutdown(void);\n\n" +
        shared_types("CALX_PANIC_TYPES", 1,
        "/* A panic in the library: what went wrong, where, the Calx calls that led there, innermost first,\n"
        " * a line each, or \"\" if they can't be read, the @export_c function it happened in, or NULL\n"
        " * for one on a thread of the library's own, and the context std.panic's push_context gave the\n"
        " * thread, innermost first, a line each, as \"while: entity 7 12\\n\", or \"\". */\n"
        "typedef struct calx_panic {\n"
        "    const char* message;  /* \"index 3 is out of bounds for length 2\" */\n"
        "    const char* location; /* \"core.calx:42:13\", or the part of the runtime, such as \"std.thread\" */\n"
        "    const char* trace;\n"
        "    const char* function;\n"
        "    const char* context;\n"
        "} calx_panic;\n") +
        "/* Has `hook` called with `ctx` for each panic in the library from now on, on the thread that\n"
        " * panicked, before the call it happened in returns; the panic is only valid during the call.\n"
        " * Without a hook, or after calx_on_panic(NULL, NULL), a panic is written to standard error, as\n"
        " * a Calx program's is. It can be called before calx_init(), and lasts until it's called again. */\n"
        "void calx_on_panic(void (*hook)(void* ctx, const calx_panic* panic), void* ctx);\n\n"
        "/* The panic that stopped the library, or NULL if none has: valid until the next calx_init(). */\n"
        "const calx_panic* calx_panicked(void);\n";
    header_enums(s, program, names);
    std::unordered_set<std::string> taken = header_names(program, names);
    header_structs(s, program, names, guard, taken);
    for (const Item* f : program.c_exports) {
        s += "\n";
        std::vector<std::string> own;
        for (const Param& p : f->params) own.emplace_back(names.text(p.name));
        own = c_members(own, taken);
        std::string ps;
        for (std::size_t i = 0; i < own.size(); i++) ps += (i ? ", " : "") + c_decl(f->params[i].local->type, own[i]);
        bool c_only = c_word_kind(f->export_name) == CWord::cpp;
        if (c_only) s += "#ifndef __cplusplus /* the name is a word of C++'s, which only C can call it by */\n";
        header_doc(s, f->doc, "");
        s += c_decl(f->result_type, std::string(f->export_name) + "(" + (ps.empty() ? std::string("void") : ps) + ")") + ";\n";
        if (c_only) s += "#endif\n";
    }
    s += "\n#ifdef __cplusplus\n}\n#endif\n\n#endif\n";
    return s;
}

}  // namespace calx
