#include "effects.h"

#include <algorithm>
#include <deque>
#include <set>
#include <type_traits>
#include <unordered_set>

namespace calx {

namespace {

struct EffectWords {
    std::string_view name;
    std::string_view does;  // after "it can"
};
constexpr EffectWords kWords[kEffects] = {
    {"clock", "read the clock or wait"},
    {"random", "use the system's random numbers"},
    {"files", "use files"},
    {"network", "use the network"},
    {"environment", "read the environment"},
    {"processes", "use other processes or signals"},
    {"globals", "use what the whole program shares"},
    {"threads", "use threads or queues"},
    {"terminal", "use the terminal"},
    {"native", "run code Calx can't look into"},
    {"addresses", "tell where things are in memory"},
};

// What the runtime's functions do, by the module of std that calls them. A module that isn't here is
// taken for `native`, and tests/basics/effects_list.calx fails when one of std's is missing.
struct ModuleEffect {
    std::string_view module;  // it, or with a `.` at its end, all those in it
    std::uint16_t bits;
};
constexpr ModuleEffect kModules[] = {
    {"std.fs", fx_files}, {"std.sqlite", fx_files},
    {"std.net", fx_network}, {"std.net.", fx_network}, {"std.http", fx_network}, {"std.http.", fx_network},
    {"std.env", fx_environment}, {"std.keyring", fx_environment},
    // The commit, the branch and the time are of the build, and none of them is in the program.
    {"std.build", fx_environment}, {"std.build_info", fx_environment},
    {"std.process", fx_processes}, {"std.signal", fx_processes},
    {"std.time", fx_clock}, {"std.sim", fx_clock},
    {"std.thread", fx_threads}, {"std.stacks", fx_threads},
    {"std.sync", fx_threads}, {"std.ring", fx_threads}, {"std.buffers", fx_threads}, {"std.stage", fx_threads}, {"std.workers", fx_threads},
    {"std.io", fx_terminal}, {"std.term", fx_terminal},
    {"std.probe", fx_globals}, {"std.random", fx_random},
    {"std.plugin", fx_native}, {"std.plugin.", fx_native}, {"std.c", fx_native}, {"std.registration", fx_globals},
    // These give the same answer for the same bytes, or keep what they read to themselves.
    {"std.bytes", 0}, {"std.csv", 0}, {"std.json", 0}, {"std.html", 0}, {"std.bz2", 0}, {"std.crypto", 0}, {"std.crypto.", 0}, {"std.hash", 0},
    {"std.xz", 0}, {"std.image.", 0}, {"std.image", 0}, {"std.lz4", 0}, {"std.opus", 0}, {"std.regex", 0}, {"std.regex.", 0},
    {"std.textwrap", 0}, {"std.unicode", 0}, {"std.unicode.", 0}, {"std.zlib", 0}, {"std.zstd", 0}, {"std.zip", 0},
    {"std.path", 0}, {"std.panic", 0}, {"std.pool", 0}, {"std.memory", 0}, {"std.core", 0}, {"std.bounded", 0}, {"std.check.", 0},
    // How long a check may take, and how much memory. See `limits_count`.
    {"std.check", 0}, {"std.model", 0}, {"std.schedule", fx_clock},
    // Its level and where it writes, which are the program's. The functions that only log are `closed`.
    {"std.log", fx_globals},
};

// Those that do something else than the rest of their module.
struct FunctionEffect {
    std::string_view name;
    std::uint16_t bits;
};
constexpr FunctionEffect kFunctions[] = {
    {"cx_crypto_random", fx_random}, {"cx_rsa_generate", fx_random}, {"cx_rsa_encrypt", fx_random},
    {"cx_rsa_private_op", fx_random}, {"cx_clock_ns", fx_clock}, {"cx_clock_unix_ms", fx_clock},
    {"cx_env_os", 0}, {"cx_env_arch", 0}, {"cx_fs_separator", 0},
    {"cx_workers", fx_environment}, {"cx_set_workers", fx_globals}, {"cx_panic_hook_arm", fx_globals},
    {"cx_panic_hook_wait", fx_globals}, {"cx_panic_hook_done", fx_globals},
    {"cx_process_memory", fx_environment}, {"cx_process_memory_limit", fx_environment},
    {"cx_sched_inside", fx_globals}, {"cx_sched_choose", fx_globals},
    {"cx_log_config", fx_files | fx_globals}, {"cx_log_write", fx_terminal},
    {"cx_alloc", 0}, {"cx_free", 0}, {"memcpy", 0}, {"memmove", 0}, {"memset", 0}, {"strlen", 0},
};

// Functions that aren't looked into: what they read goes nowhere but a log, or is what the test was
// asked to run with, which is part of what `calx test --affected` compares.
bool closed(std::string_view module, std::string_view name) {
    if (module == "std.check.cases") return true;
    return module == "std.log" && (name == "debug" || name == "info" || name == "warning" || name == "error" ||
                                   name == "critical" || name == "log");
}

// They're beside each other in `BMethod`, the first and the last of them here.
bool is_atomic(BMethod m) { return m >= BMethod::ptr_atomic_load_relaxed && m <= BMethod::ptr_atomic_fetch_and_acq_rel; }

std::uint16_t of_method(BMethod m) {
    if (is_atomic(m)) return fx_threads;
    switch (m) {
        case BMethod::queue_send: case BMethod::queue_next: case BMethod::queue_wait: case BMethod::queue_wait_for:
        case BMethod::queue_sender: case BMethod::queue_share: case BMethod::queue_close: case BMethod::thread_spawn:
        case BMethod::thread_join: return fx_threads;
        case BMethod::lib_open: case BMethod::lib_find: case BMethod::lib_has: case BMethod::lib_close: return fx_native;
        case BMethod::ptr_addr: return fx_addresses;
        default: return 0;
    }
}

const char* words_of_method(BMethod m) {
    switch (m) {
        case BMethod::thread_spawn: return "starts a thread";
        case BMethod::thread_join: return "waits for a thread";
        case BMethod::lib_open: case BMethod::lib_find: case BMethod::lib_has: case BMethod::lib_close: return "uses a library it opens";
        case BMethod::ptr_addr: return "takes an address as a number, which is another each time it runs";
        default: return is_atomic(m) ? "uses memory that threads share" : "uses a queue";
    }
}

// Goes over everything in a function's body, what a loop over an iterator calls and the defaults a call
// fills in among it, and its patterns where `F` takes those.
template <class F>
struct Walk {
    F& each;
    void expr(Expr* e) {
        if (!e) return;
        each(e);
        for (Expr* a : e->ordered_args) {
            bool written = false;
            for (const Arg& w : e->args) written = written || w.value == a;
            if (!written && a != (e->callee ? e->callee->lhs : nullptr)) expr(a);
        }
        pattern(e->parts->let_pattern);
        for (const MatchArm& a : e->parts->arms) pattern(a.pattern);
        each_child(e, [this](Expr* c) { expr(c); }, [this](Block* b) { block(b); });
    }
    void pattern(Pattern* p) {
        if constexpr (std::is_invocable_v<F&, Pattern*>) {
            if (!p) return;
            each(p);
            for (Pattern* x : p->elems) pattern(x);
            for (const FieldPattern& f : p->fields) pattern(f.pattern);
        }
    }
    void block(Block* b) {
        if (!b) return;
        for (Stmt* s : b->stmts) {
            expr(s->iter_next);
            pattern(s->pattern);
            if constexpr (std::is_invocable_v<F&, Stmt*>) each(s);
        }
        each_child(b, [this](Expr* c) { expr(c); }, [this](Block* c) { block(c); });
    }
};
template <class... Fs>
struct Each : Fs... {
    using Fs::operator()...;
};
template <class... Fs>
Each(Fs...) -> Each<Fs...>;
template <class F>
void walk(const Item* f, F&& each) {
    Walk<F> w{each};
    w.block(f->body);
}

// A value of `t` that a built-in method of a `receiver` is given to call, such as what `map` does with
// each element, rather than to keep, as `push` does on a list of them.
bool calls_it(const Type* t, const Type* receiver) {
    if (!t || t->kind != TypeKind::fn_) return false;
    return !receiver || (receiver != t && receiver->elem != t && receiver->key != t);
}

bool same_shape(const Type* a, const Type* b) {
    if (a == b) return true;
    if (a->kind != TypeKind::fn_ || b->kind != TypeKind::fn_ || a->elem != b->elem || a->elems.size() != b->elems.size()) return false;
    for (std::size_t i = 0; i < a->elems.size(); i++) {
        if (a->elems[i] != b->elems[i]) return false;
    }
    return true;
}

// Whether a function with this one's parameters is called through a `fn(...)` like `t`.
bool fits(const Item* f, const Type* t) {
    if (t->kind != TypeKind::fn_ || f->params.size() != t->elems.size() || f->result_type != t->elem) return false;
    for (std::size_t i = 0; i < f->params.size(); i++) {
        if (!f->params[i].local || f->params[i].local->type != t->elems[i]) return false;
    }
    return true;
}

// The functions and `dyn`s a value of `t` can hold, or `any` where it can't be told: behind a pointer,
// or in a `dyn`, whose own type is hidden.
struct Held {
    std::vector<const Type*> fns;
    bool any = false;
};
void hold(const Type* t, Held& out, std::unordered_set<const Type*>& seen) {
    if (!t || out.any || !seen.insert(t).second) return;
    switch (t->kind) {
        case TypeKind::fn_: out.fns.push_back(t); return;
        case TypeKind::dyn: case TypeKind::pointer: case TypeKind::library: case TypeKind::receiver: out.any = true; return;
        case TypeKind::struct_:
            for (const FieldDecl& f : t->item->fields) hold(f.resolved, out, seen);
            return;
        case TypeKind::enum_:
            for (const VariantDecl& v : t->item->variants) {
                for (const Type* x : v.types) hold(x, out, seen);
            }
            return;
        case TypeKind::closure:
            for (const Local* l : t->item->captures) hold(l->type, out, seen);
            return;
        default:
            hold(t->elem, out, seen);
            hold(t->key, out, seen);
            if (t->kind == TypeKind::tuple) {
                for (const Type* x : t->elems) hold(x, out, seen);
            }
    }
}

// Every `fn(...)` and `dyn` that whoever gives a value of `t` can give: in it, and in what calling one
// of those gives back or fills in.
void gather(const Type* t, std::unordered_set<const Type*>& out, std::unordered_set<const Type*>& seen) {
    if (!t || !seen.insert(t).second) return;
    if (t->kind == TypeKind::fn_) {
        out.insert(t);
        gather(t->elem, out, seen);
        for (std::size_t i = 0; i < t->elems.size(); i++) {
            if (i < t->modes.size() && t->modes[i] == static_cast<std::uint8_t>(ParamMode::mut)) gather(t->elems[i], out, seen);
        }
        return;
    }
    if (t->kind == TypeKind::dyn) out.insert(t);
    if (t->kind == TypeKind::dyn || t->kind == TypeKind::tuple) {
        for (const Type* x : t->elems) {
            // The interface's own functions are a part of the `dyn`, and not values by themselves.
            if (t->kind == TypeKind::tuple) {
                gather(x, out, seen);
                continue;
            }
            gather(x->elem, out, seen);
            for (std::size_t i = 0; i < x->elems.size(); i++) {
                if (i < x->modes.size() && x->modes[i] == static_cast<std::uint8_t>(ParamMode::mut)) gather(x->elems[i], out, seen);
            }
        }
        return;
    }
    if (t->kind == TypeKind::struct_ && t->item) {
        for (const FieldDecl& f : t->item->fields) gather(f.resolved, out, seen);
    } else if (t->kind == TypeKind::enum_ && t->item) {
        for (const VariantDecl& v : t->item->variants) {
            for (const Type* x : v.types) gather(x, out, seen);
        }
    } else {
        gather(t->elem, out, seen);
        gather(t->key, out, seen);
    }
}

}  // namespace

std::string_view effect_name(int bit) { return kWords[bit].name; }
std::string_view effect_words(int bit) { return kWords[bit].does; }

std::uint16_t effect_named(std::string_view name) {
    if (name == "given") return fx_given;
    for (int i = 0; i < kEffects; i++) {
        if (kWords[i].name == name) return static_cast<std::uint16_t>(1u << i);
    }
    return 0;
}

Effects::Effects(const Program& program, const Names& names, Reach& reach, bool limits_count, bool library)
    : prog_(program), names_(names), reach_(reach), limits_count_(limits_count), emitted_(program.fns.begin(), program.fns.end()) {
    std::unordered_set<const Type*> seen;
    for (const Item* f : program.fns) {
        if (library && f->exported) {
            for (const Param& p : f->params) {
                if (p.local) gather(p.local->type, foreign_, seen);
            }
        }
        walk(f, [&](Expr* e) {
            if (e->kind == ExprKind::call && e->call == CallKind::builtin_method && e->bmethod == BMethod::lib_find) gather(e->type, foreign_, seen);
        });
    }
    for (const Module* m : program.modules) {
        if (m->builtin || (!m->name.parts.empty() && names.text(m->name.parts[0]) == "std")) continue;
        for (const Item* it : m->items) {
            if (it->kind == ItemKind::fn && it->is_extern) c_functions_.push_back(it);
            if (it->kind != ItemKind::extern_block) continue;
            for (const Item* f : it->members) c_functions_.push_back(f);
        }
    }
}

std::string Effects::module_of(const Item* f) const {
    std::string s;
    if (!f->module) return s;
    for (Name n : f->module->name.parts) s += (s.empty() ? "" : ".") + std::string(names_.text(n));
    return s;
}

std::string Effects::name(const Item* f) const {
    if (f->is_closure || !f->name) return "a closure";
    std::string s(names_.text(f->name));
    if (f->impl_type) s = std::string(f->impl_type->name) + "." + s;
    std::string m = module_of(f);
    return m.rfind("std.", 0) == 0 && !f->is_extern ? m + "." + s : s;
}

bool Effects::foreign(const Item* f) const {
    return f->is_extern && module_of(f).rfind("std.", 0) != 0 && !(f->module && f->module->builtin);
}

std::uint16_t Effects::c_function(const Item* f) const {
    if (f->effects_said) return f->effects & ((1u << kEffects) - 1);
    if (foreign(f)) return fx_native;
    std::string m = module_of(f);
    std::string_view n = names_.text(f->name);
    if (!limits_count_ && (m == "std.check" || m == "std.model" || m == "std.schedule")) return 0;
    for (const FunctionEffect& e : kFunctions) {
        if (e.name == n) return e.bits;
    }
    for (const ModuleEffect& e : kModules) {
        if (e.module.back() == '.' ? m.rfind(e.module, 0) == 0 : m == e.module) return e.bits;
    }
    return f->module && f->module->builtin ? 0 : fx_native;
}

bool Effects::is_panic(const Type* t) const {
    return t && t->kind == TypeKind::struct_ && t->item && names_.text(t->item->name) == "Panic" && module_of(t->item) == "std.panic";
}

bool Effects::holds_panic(const Type* t, std::unordered_set<const Type*>& looked) const {
    if (!t || !looked.insert(t).second) return false;
    if (is_panic(t)) return true;
    if (t->kind == TypeKind::struct_ && t->item) {
        for (const FieldDecl& f : t->item->fields) {
            if (holds_panic(f.resolved, looked)) return true;
        }
        return false;
    }
    if (t->kind == TypeKind::enum_ && t->item) {
        for (const VariantDecl& v : t->item->variants) {
            for (const Type* x : v.types) {
                if (holds_panic(x, looked)) return true;
            }
        }
        return false;
    }
    if (t->kind == TypeKind::tuple) {
        for (const Type* x : t->elems) {
            if (holds_panic(x, looked)) return true;
        }
        return false;
    }
    if (t->kind == TypeKind::fn_ || t->kind == TypeKind::dyn) return false;
    return holds_panic(t->elem, looked) || holds_panic(t->key, looked);
}

const Effects::Own& Effects::own(const Item* f) {
    auto [at, fresh] = own_.try_emplace(f);
    Own& o = at->second;
    if (!fresh) return o;
    auto add = [&](std::uint16_t bits, std::string_view what) {
        for (int i = 0; i < kEffects; i++) {
            if ((bits & (1u << i)) && !(o.bits & (1u << i))) o.what[i] = what;
        }
        o.bits |= bits;
    };
    if (f->is_extern) {
        add(c_function(f), "");
        return o;
    }
    const Item* written = f->origin ? f->origin : f;
    if (written->isolate == 9 || written->isolate == 10) add(fx_globals, "uses a `Global`");
    if (written->isolate >= 4 && written->isolate <= 8) add(fx_native, "calls a plugin");
    if (f->name && names_.text(written->name) == "context" && module_of(written) == "std.panic") add(fx_globals, "reads the context its callers gave the thread");
    auto calls = [&](const Type* t, std::uint32_t k) {
        std::pair<const Type*, std::uint32_t> v{t, k};
        if (std::find(o.values.begin(), o.values.end(), v) == o.values.end()) o.values.push_back(v);
    };
    // What a caught panic says of its callers and its thread is as `context()`. What std.check and the
    // like take from one is the place, which isn't theirs.
    std::string home = module_of(written);
    auto reads = [&](const Type* t, std::uint32_t field) {
        if (!is_panic(t) || field >= t->item->fields.size()) return;
        if (home.rfind("std.", 0) == 0 && home != "std.panic") return;
        std::string_view n = names_.text(t->item->fields[field].name);
        if (n == "context" || n == "thread" || n == "trace") {
            add(fx_globals, "reads a panic's `" + std::string(n) + "`, which is up to its callers");
        }
    };
    // A field that's given another value isn't read.
    std::unordered_set<const Expr*> written_to;
    walk(f, Each{[&](Stmt* s) {
        if (s->kind == StmtKind::assign && !s->compound) written_to.insert(s->target);
    }, [&](Pattern* p) {
        if (p->kind != PatternKind::record) return;
        for (const FieldPattern& x : p->fields) {
            if (!x.pattern || x.pattern->kind != PatternKind::wildcard) reads(p->type, x.index);
        }
    }, [&](Expr* e) {
        if (e->kind == ExprKind::field && e->lhs && !e->is_tuple_index && !written_to.count(e)) reads(e->lhs->type, e->field_index);
        if (e->kind != ExprKind::call) return;
        if (e->call == CallKind::builtin_method) {
            // The standard library's own are how it finds memory that threads share, which counts as that.
            if (e->bmethod == BMethod::ptr_addr && module_of(written).rfind("std.", 0) == 0) return;
            if (std::uint16_t b = of_method(e->bmethod)) add(b, words_of_method(e->bmethod));
            const Type* receiver = e->callee && e->callee->lhs ? e->callee->lhs->type : nullptr;
            for (const Arg& a : e->args) {
                if (a.value && calls_it(a.value->type, receiver)) calls(a.value->type, 0);
            }
        } else if (e->call == CallKind::value && e->callee->type->kind == TypeKind::fn_) {
            if (e->callee->type->c_abi) add(fx_native, "calls a C function by its address");
            else calls(e->callee->type, 0);
        } else if (e->call == CallKind::dyn) {
            calls(e->callee->lhs->type, e->field_index);
        }
    }});
    return o;
}

std::vector<EffectPath> Effects::of(const Item* root, bool given, bool& dead, const std::unordered_set<const Type*>* only) {
    dead = false;
    // Outward from the function, a step at a time, so the first way found to an effect is a shortest.
    struct Seen {
        const void* from = nullptr;
        const Item* fn = nullptr;  // null for a constant or a type, which has no place in a path
    };
    std::unordered_map<const void*, Seen> seen;
    std::deque<const void*> work;
    std::unordered_map<const void*, const Type*> types;
    std::unordered_map<const void*, const Type*> shown;  // by a place in the type that isn't its own
    std::unordered_map<const void*, const Item*> consts;
    std::vector<EffectPath> out;
    std::uint16_t found = 0;
    auto path = [&](const void* at) {
        std::vector<const Item*> p;
        for (; at; at = seen.at(at).from) {
            if (const Item* f = seen.at(at).fn) p.push_back(f);
        }
        std::reverse(p.begin(), p.end());
        return p;
    };
    // What it's given to use: the types a generic function is for, and with them the functions they
    // have for an interface.
    std::unordered_set<const Type*> handed;
    if (only) {
        handed = *only;
    } else if (given) {
        for (const Type* t : root->type_args) handed.insert(t);
    }
    auto push_fn = [&](const Item* f, const void* from) {
        if (f->impl_type && f->interface_item && handed.count(f->impl_type)) return;
        if (f->is_closure) {
            for (const Type* t : handed) {
                if (t->kind == TypeKind::closure && t->item == f) return;
            }
            if (!emitted_.count(f)) {
                dead = true;
                return;
            }
        }
        if (seen.try_emplace(f, Seen{from, f}).second) work.push_back(f);
    };
    auto push_type = [&](const Type* t, const void* from) {
        if (handed.count(t)) return;
        if (seen.try_emplace(t, Seen{from, nullptr}).second) {
            types[t] = t;
            work.push_back(t);
        }
    };
    auto push_shown = [&](const Type* t, const void* from) {
        if (handed.count(t)) return;
        const void* key = reinterpret_cast<const char*>(t) + 1;
        if (seen.try_emplace(key, Seen{from, nullptr}).second) {
            shown[key] = t;
            work.push_back(key);
        }
    };
    auto push_const = [&](const Item* c, const void* from) {
        if (seen.try_emplace(c, Seen{from, nullptr}).second) {
            consts[c] = c;
            work.push_back(c);
        }
    };
    // A `fn(...)` or a `dyn` it calls was made by something it reaches, which counts that as calling
    // it, or came from outside.
    Held from_outside;
    std::unordered_set<const Type*> held;
    for (const Param& p : root->params) {
        if (p.local) hold(p.local->type, from_outside, held);
    }
    struct Called {
        const Type* type;
        std::uint32_t which;
        const void* by;
    };
    std::vector<Called> values;
    std::set<std::pair<const Type*, std::uint32_t>> values_seen;
    push_fn(root, nullptr);
    auto drain = [&] {
        while (!work.empty()) {
            const void* at = work.front();
            work.pop_front();
            const Reached* r;
            if (auto t = types.find(at); t != types.end()) {
                r = &reach_.type(t->second);
            } else if (auto s = shown.find(at); s != shown.end()) {
                r = &reach_.shown(s->second);
            } else if (auto c = consts.find(at); c != consts.end()) {
                r = &reach_.constant(c->second);
            } else {
                const Item* f = seen.at(at).fn;
                if (f != root && closed(module_of(f), names_.text(f->name))) continue;
                const Own& o = own(f);
                for (int i = 0; i < kEffects; i++) {
                    if ((o.bits & (1u << i)) && !(found & (1u << i))) {
                        found |= static_cast<std::uint16_t>(1u << i);
                        out.push_back({i, path(at), o.what[i]});
                    }
                }
                for (const auto& [t, k] : o.values) {
                    if (values_seen.insert({t, k}).second) values.push_back({t, k, at});
                }
                r = &reach_.fn(f);
                if (!(found & fx_globals)) {
                    std::unordered_set<const Type*> looked;
                    for (const Type* t : r->compared) {
                        if ((found & fx_globals) || !holds_panic(t, looked)) continue;
                        found |= fx_globals;
                        out.push_back({6, path(at), "compares a whole panic, whose `context` is up to its callers"});
                    }
                }
            }
            for (const Item* g : r->fns) push_fn(g, at);
            for (const Item* c : r->consts) push_const(c, at);
            for (const Type* t : r->types) push_type(t, at);
            for (const Type* t : r->shown) push_shown(t, at);
        }
    };
    drain();
    // One from outside can be any the program makes with that type. Those bring more in, until
    // nothing new does.
    std::vector<bool> open;
    for (std::size_t i = 0; !given && i < values.size(); i++) {
        open.resize(values.size(), true);
        if (!open[i]) continue;
        auto [t, which, at] = values[i];
        // What's shared by the whole program, or came in a message, can hold any too.
        bool outside = from_outside.any || (found & (fx_globals | fx_threads | fx_native));
        for (const Type* x : from_outside.fns) outside = outside || same_shape(x, t);
        if (!outside) continue;
        open[i] = false;
        std::uint16_t before = found;
        bool of_another = false;
        for (const Type* x : foreign_) of_another = of_another || same_shape(x, t);
        if (of_another && !(found & fx_native)) {
            found |= fx_native;
            out.push_back({9, path(at), "calls what another program or library can give it"});
        }
        if (t->kind == TypeKind::dyn) {
            for (const Reach::Table& table : reach_.tables()) {
                if (table.dyn == t && which < table.fns.size()) push_fn(table.fns[which], at);
            }
        } else {
            for (const Item* g : prog_.fns) {
                if ((g->is_closure ? g->plain : true) && fits(g, t)) push_fn(g, at);
            }
            if (t->unsafe_fn) {
                for (const Item* g : c_functions_) {
                    if (fits(g, t)) push_fn(g, at);
                }
            }
        }
        drain();
        if (found != before) i = static_cast<std::size_t>(-1);  // ones passed over may be from outside now
    }
    // A type it also makes values of is one it has by itself, so what those do counts.
    std::unordered_set<const Type*> left = handed;
    if (!left.empty()) {
        for (const auto& [at, how] : seen) {
            if (!how.fn) continue;
            walk(how.fn, [&](Expr* e) {
                // A constant or a variant without a payload can look like an ordinary name.
                if (e->is_const || e->ref == Ref::const_ || e->ref == Ref::variant ||
                    e->kind == ExprKind::struct_lit || e->kind == ExprKind::array_lit || e->kind == ExprKind::tuple ||
                    e->call == CallKind::construct || e->call == CallKind::variant || e->call == CallKind::convert ||
                    e->call == CallKind::prim_static || e->kind == ExprKind::binary || e->kind == ExprKind::unary) {
                    left.erase(e->type);
                }
            });
        }
    }
    if (left.size() < handed.size()) return of(root, given, dead, &left);
    std::sort(out.begin(), out.end(), [](const EffectPath& a, const EffectPath& b) { return a.bit < b.bit; });
    return out;
}

namespace {

// Where `f` calls `g`, or makes a value of it, or else its name.
Span call_site(const Item* f, const Item* g, bool& found) {
    Span at = f->name_span;
    found = false;
    walk(f, [&](Expr* e) {
        if (found) return;
        bool is = e->item == g || (e->type && e->type->kind == TypeKind::closure && e->type->item == g);
        for (const Item* d : e->parts->dyn_fns) is = is || d == g;
        if (is) {
            at = e->span;
            found = true;
        }
    });
    return at;
}

std::string allowed(std::uint16_t bits) {
    std::string s;
    for (int i = 0; i < kEffects; i++) {
        if (bits & (1u << i)) s += (s.empty() ? "\"" : ", \"") + std::string(effect_name(i)) + "\"";
    }
    if (bits & fx_given) s += s.empty() ? "\"given\"" : ", \"given\"";
    return s;
}

// The function in the interface that `f` implements it for, if that says what may be depended on.
const Item* said_in_interface(const Item* f, const Names& names) {
    if (!f->interface_item) return nullptr;
    const Item* iface = f->interface_item;
    for (const Item* i = iface; i; i = i->origin) {
        for (const Item* m : i->members) {
            if (m->kind == ItemKind::fn && names.text(m->name) == names.text(f->name) && m->effects_said) return m;
        }
    }
    return nullptr;
}

}  // namespace

bool says_effects(const std::vector<Module*>& modules) {
    for (const Module* m : modules) {
        for (const Item* it : m->items) {
            if (it->effects_said && !it->is_extern) return true;
            for (const Item* member : it->members) {
                if (member->effects_said && !member->is_extern) return true;
            }
        }
    }
    return false;
}

void check_effects(const Program& program, const Sources& sources, const Names& names, const EmitOptions& options,
                   Diagnostics& diags) {
    // Nothing's worked out for a program that says nothing.
    if (!says_effects(program.modules)) return;
    Reach reach(program, sources, names, options);
    Effects effects(program, names, reach, true, options.library);
    // Each instance of a generic function is checked, and the first that fails is enough.
    std::unordered_set<const Item*> failed;
    for (const Item* f : program.fns) {
        if (f->is_closure || !f->body) continue;
        const Item* written = f->origin ? f->origin : f;
        const Item* own = written->effects_said ? written : nullptr;
        const Item* shared = said_in_interface(f, names);
        if ((!own && !shared) || failed.count(written)) continue;
        // Both hold, so code that has only the interface can go by what it says there.
        std::uint16_t both = static_cast<std::uint16_t>((own ? own->effects : 0xFFFF) & (shared ? shared->effects : 0xFFFF));
        bool dead;
        std::vector<EffectPath> paths = effects.of(f, (both & fx_given) != 0, dead);
        if (dead) continue;
        for (const EffectPath& p : paths) {
            if (both & (1u << p.bit)) continue;
            const Item* said = own && !(own->effects & (1u << p.bit)) ? own : shared;
            // One that only says less of what it's given has no path of its own to that.
            if (!said || (said->effects & (1u << p.bit))) said = own ? own : shared;
            failed.insert(written);
            std::uint16_t may = said->effects;
            std::string marked = may == 0 ? "`@deterministic`" : "`@effects(" + allowed(may) + ")`";
            std::string what = "`" + effects.name(f) + "` is " + marked + (said == written ? "" : " in its interface") + ", but it can " +
                               std::string(effect_words(p.bit));
            diags.error(written->name_span, std::move(what));
            constexpr std::size_t kSteps = 6;
            for (std::size_t i = 0; i + 1 < p.through.size(); i++) {
                if (i == kSteps) {
                    diags.note(p.through[i]->name_span, "and " + std::to_string(p.through.size() - 1 - i) + " more calls, to `" +
                                                             effects.name(p.through.back()) + "`");
                    break;
                }
                bool found;
                Span at = call_site(p.through[i], p.through[i + 1], found);
                std::string next = p.through[i + 1]->is_closure ? "this closure" : "`" + effects.name(p.through[i + 1]) + "`";
                std::string who = p.through[i]->is_closure ? "a closure" : "`" + effects.name(p.through[i]) + "`";
                if (!found) diags.note(at, who + " can come to " + next + " through a value it uses or drops");
                else diags.note(at, who + (p.through[i + 1]->is_closure ? " makes " : " uses ") + next + " here");
                // How the standard library comes to it is its own business.
                if (effects.module_of(p.through[i + 1]).rfind("std.", 0) == 0) break;
            }
            if (!p.ends.empty() && effects.module_of(p.through.back()).rfind("std.", 0) != 0) {
                diags.note(p.through.back()->name_span, "`" + effects.name(p.through.back()) + "` " + p.ends);
            }
        }
    }
}

std::string list_effects(const Program& program, const Sources& sources, const Names& names, const EmitOptions& options,
                         bool json) {
    Reach reach(program, sources, names, options);
    Effects effects(program, names, reach, true, options.library);
    const Module* main = program.modules.back();
    struct Row {
        const Item* fn;
        std::vector<EffectPath> paths;
        bool used = false;
    };
    // In the order they're written, a generic function's instances as one.
    std::vector<Row> rows;
    std::unordered_map<const Item*, std::size_t> at;
    auto add = [&](const Item* f) {
        if (f->kind == ItemKind::fn && !f->is_extern && f->body) {
            at[f] = rows.size();
            rows.push_back({f, {}, false});
        }
    };
    for (const Item* it : main->items) {
        add(it);
        if (it->kind == ItemKind::impl) {
            for (const Item* m : it->members) add(m);
        }
    }
    for (const Item* f : program.fns) {
        auto r = at.find(f->origin ? f->origin : f);
        if (r == at.end()) continue;
        Row& row = rows[r->second];
        bool dead;
        std::vector<EffectPath> paths = effects.of(f, false, dead);
        if (dead) continue;
        row.used = true;
        for (EffectPath& p : paths) {
            if (std::none_of(row.paths.begin(), row.paths.end(), [&](const EffectPath& q) { return q.bit == p.bit; })) {
                row.paths.push_back(std::move(p));
            }
        }
    }
    auto through = [&](const EffectPath& p) {
        std::string s;
        for (std::size_t i = 1; i < p.through.size(); i++) {
            s += (s.empty() ? "" : " > ") + effects.name(p.through[i]);
            if (effects.module_of(p.through[i]).rfind("std.", 0) == 0) return s;
        }
        if (!p.ends.empty()) s += (s.empty() ? "" : ", which ") + p.ends;
        return s;
    };
    std::string out;
    std::size_t width = 0;
    for (const Row& r : rows) width = std::max(width, std::min<std::size_t>(40, effects.name(r.fn).size()));
    for (Row& r : rows) {
        std::sort(r.paths.begin(), r.paths.end(), [](const EffectPath& a, const EffectPath& b) { return a.bit < b.bit; });
        std::string name = effects.name(r.fn);
        auto [line, col] = sources.file(r.fn->name_span.file).position(r.fn->name_span.begin);
        (void)col;
        if (json) {
            out += "{\"schema\":1,\"function\":\"" + name + "\",\"line\":" + std::to_string(line) + ",\"known\":" + (r.used ? "true" : "false") + ",\"effects\":[";
            for (std::size_t i = 0; i < r.paths.size(); i++) {
                out += std::string(i ? "," : "") + "{\"effect\":\"" + std::string(effect_name(r.paths[i].bit)) + "\",\"through\":\"" +
                       through(r.paths[i]) + "\"}";
            }
            out += "]}\n";
            continue;
        }
        if (name.size() < width) name.resize(width, ' ');
        if (!r.used) {
            out += name + "  not known: it's generic, and nothing here uses it\n";
        } else if (r.paths.empty()) {
            out += name + "  none\n";
        } else {
            for (std::size_t i = 0; i < r.paths.size(); i++) {
                std::string way = through(r.paths[i]);
                out += (i ? std::string(name.size(), ' ') : name) + "  " + std::string(effect_name(r.paths[i].bit)) +
                       (way.empty() ? "" : ": " + way) + "\n";
            }
        }
    }
    return out;
}

}  // namespace calx
