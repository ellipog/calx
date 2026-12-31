#include "moves.h"
#include "incr.h"
#include "jobs.h"

#include <algorithm>
#include <atomic>
#include <memory>
#include <string>
#include <thread>
#include <unordered_map>
#include <unordered_set>
#include <vector>

namespace calx {

namespace {

std::string q(std::string_view s) { return "`" + std::string(s) + "`"; }

// Types the checker couldn't work out behave as `Copy`, so they never cause an error here.
bool copyable(const Type* t) { return !t || is_copy(t); }

// What an expression's value is for: to keep, which moves it; to look at; or to change.
enum class Use : std::uint8_t { consume, view, change };

// Why a local doesn't own its value.
enum class ViewOf : std::uint8_t { none, read_param, mut_param, element, mut_element, part, mut_part, capture };

bool is_local_name(const Expr* e) {
    return (e->kind == ExprKind::name || e->kind == ExprKind::self) && e->ref == Ref::local && e->local;
}

// The local a place such as `a.b[i].c` or `opt!` is part of, or null for a new value.
Local* place_root(const Expr* e) {
    while (true) {
        if (e->kind == ExprKind::name || e->kind == ExprKind::self) return e->ref == Ref::local ? e->local : nullptr;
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
}

// A list or a `String` that a loop would keep from one pass to the next (`Local::kept_in`), and the
// function or closure the loop is in.
struct Kept {
    Item* fn;
    Local* local;
};

// Whether anything can tell that a list or a `String` that starts empty has memory: by asking how
// much room it has, or for a pointer to it, which is null when it has none. That's the code that
// names it, or a function it's given to, however far down. One given to code that isn't known counts
// as asked.
//
// Each function's body is gone over once, for everything that's named in it, so many loops in one
// function don't go over it many times.
class Rooms {
public:
    Rooms(const Names& names, const Sources& sources) : names_(names), sources_(sources) {}

    bool asked(const Item* fn, const Local* l) {
        const Item* in = fn;
        while (in->closure_in) in = in->closure_in;
        home_ = !in->origin && sources_.file(in->module->file).text.size() <= kLargeModuleBytes ? in->module : nullptr;
        std::unordered_map<const Local*, bool>& known = known_[home_];
        std::vector<Given> todo{{fn, l}};
        std::unordered_set<const Local*> seen{l};
        for (std::size_t i = 0; i < todo.size(); i++) {
            auto [f, name] = todo[i];
            if (auto it = known.find(name); it != known.end()) {
                if (it->second) return known[l] = true;
                continue;
            }
            const Body& body = uses(f);
            auto at = body.find(name);
            if (at == body.end()) continue;
            const Uses& u = at->second;
            // The standard library's functions use a pointer along with the length.
            bool yes = u.room || u.unknown || (u.pointer && !(f->module && is_std(f->module)));
            for (const Given& g : u.given) {
                if (g.fn && tells_nothing(g.fn)) continue;
                if (g.fn && !can_tell(g.fn)) yes = true;
                else if (seen.insert(g.local).second) todo.push_back({g.fn ? g.fn : f, g.local});
            }
            if (yes) return known[name] = known[l] = true;
        }
        for (const Local* s : seen) known.emplace(s, false);
        return false;
    }

private:
    // Another name for the list: a parameter of `fn`, or, where that's null, a name a pattern binds
    // in the same function.
    struct Given {
        const Item* fn;
        const Local* local;
    };

    // What a function does with something it names.
    struct Uses {
        bool room = false;     // asks how much room it has
        bool pointer = false;  // asks for a pointer to what it holds
        bool unknown = false;  // gives it to code that isn't known
        std::vector<Given> given;
    };
    using Body = std::unordered_map<const Local*, Uses>;

    const Body& uses(const Item* f) {
        auto [it, first] = bodies_.try_emplace(f);
        if (first) {
            body_ = &it->second;
            walk(f->body);
        }
        return it->second;
    }

    // The list or text that `e` names, or null.
    static const Local* named_by(const Expr* e) {
        if (!e || !is_local_name(e) || !e->local || !e->local->type) return nullptr;
        TypeKind k = e->local->type->kind;
        return k == TypeKind::list || k == TypeKind::string || k == TypeKind::str ? e->local : nullptr;
    }

    // What `f` does with what it's given counts as known only where a change to its body also makes
    // the C of the function with the loop again, as an incremental build has it: a generic function's
    // body is a part of what its module shows, and `home_` is made again whole. It's null for an
    // instance, whose C isn't its own module's, and in a module so large that only the functions that
    // changed are made again. It never asks whether the module is one that didn't change
    // (`Module::is_stub`), as the C would then depend on what was built before.
    bool can_tell(const Item* f) const {
        if (!f || !f->body || f->body_skipped || f->isolate || f->is_extern || !f->module) return false;
        return f->origin || f->module == home_;
    }

    // A function of the standard library that isn't generic. A build after a change doesn't check
    // those again, so what they do can't be looked up. They use a list's room and its pointer to
    // fill it and to read it, and none gives a different result for it. One that does, as
    // `Consumer.try_pop_all` of `std.ring`, has to be generic.
    bool tells_nothing(const Item* f) const { return !f->origin && f->module && is_std(f->module) && f->module != home_; }

    bool is_std(const Module* m) const {
        return m->builtin || (!m->name.parts.empty() && names_.text(m->name.parts[0]) == "std");
    }

    void walk(Block* b) {
        if (b) each_child(b, [&](Expr* x) { walk(x); }, [&](Block* c) { walk(c); });
    }

    void walk(Expr* e) {
        if (const Local* l = named_by(e); l && e->parts->to_dyn) (*body_)[l].unknown = true;
        if (e->kind == ExprKind::call) call(e);
        // A closure names what's around it as the code there does.
        if (e->kind == ExprKind::closure && e->item && e->item->body) walk(e->item->body);
        // A name for all of what's matched is another name for it.
        if (e->kind == ExprKind::match) {
            if (const Local* l = named_by(e->parts->scrutinee)) {
                for (const MatchArm& a : e->parts->arms) named(a.pattern, (*body_)[l]);
            }
        }
        each_child(e, [&](Expr* x) { walk(x); }, [&](Block* b) { walk(b); });
    }

    static void named(const Pattern* p, Uses& u) {
        if (p->kind == PatternKind::or_) {
            for (const Pattern* x : p->elems) named(x, u);
        }
        if (p->kind == PatternKind::binding && p->local) u.given.push_back({nullptr, p->local});
    }

    void call(const Expr* e) {
        const Local* self = e->callee && e->callee->kind == ExprKind::field ? named_by(e->callee->lhs) : nullptr;
        switch (e->call) {
            case CallKind::builtin_method:
                if (!self) return;
                if (e->bmethod == BMethod::capacity) (*body_)[self].room = true;
                if (e->bmethod == BMethod::as_ptr || e->bmethod == BMethod::as_mut_ptr) (*body_)[self].pointer = true;
                return;
            case CallKind::builtin:
                if (e->builtin != Builtin::addr_of) return;
                for (const Arg& a : e->args) {
                    if (const Local* l = named_by(a.value)) (*body_)[l].room = true;
                }
                return;
            case CallKind::fn:
            case CallKind::method: {
                for (std::size_t i = 0; i < e->ordered_args.size(); i++) {
                    const Local* l = named_by(e->ordered_args[i]);
                    if (!l) continue;
                    Uses& u = (*body_)[l];
                    if (!e->item || i >= e->item->params.size() || !e->item->params[i].local) u.unknown = true;
                    else u.given.push_back({e->item, e->item->params[i].local});
                }
                auto placed = [&](const Local* l) {
                    return std::any_of(e->ordered_args.begin(), e->ordered_args.end(), [&](const Expr* x) { return named_by(x) == l; });
                };
                if (self && !placed(self)) (*body_)[self].unknown = true;
                for (const Arg& a : e->args) {
                    if (const Local* l = named_by(a.value); l && !placed(l)) (*body_)[l].unknown = true;
                }
                return;
            }
            // Which function runs isn't known.
            case CallKind::value:
            case CallKind::dyn:
                if (self) (*body_)[self].unknown = true;
                for (const Arg& a : e->args) {
                    if (const Local* l = named_by(a.value)) (*body_)[l].unknown = true;
                }
                return;
            default: return;
        }
    }

    const Names& names_;
    const Sources& sources_;
    const Module* home_ = nullptr;
    std::unordered_map<const Module*, std::unordered_map<const Local*, bool>> known_;  // by `home_`
    std::unordered_map<const Item*, Body> bodies_;
    Body* body_ = nullptr;  // of the function being gone over
};

class Pass {
public:
    // `kept` is given each list and `String` that a loop keeps, unless something asks for its room
    // (`Rooms`). Without it, none are kept.
    Pass(MoveContext ctx, bool report, std::vector<Kept>* kept) : ctx_(ctx), report_(report), kept_(kept) {}

    void run(Item* f) {
        closure_ = f->is_closure;
        // A closure's captures are the code around it's, which it only reads, where they are
        // (CLX-98): it can't move them, and doesn't drop them. That code's own pass is done.
        // Tracked locally in `captured_` instead of mutating `l->owns` so sibling closures can be
        // checked in parallel without data races.
        for (Local* l : f->captures) {
            captured_.insert(l);
            view_of_[l] = ViewOf::capture;
        }
        // The scan finds every local that's moved anywhere, which decides which patterns take
        // their value apart. Then the walk follows the flow of control.
        scan_ = true;
        body(f);
        scan_ = false;
        body(f);
    }

private:
    bool owns_local(const Local* l) const { return l->owns && !captured_.count(l); }
    bool closure_ = false;  // whether the function is a closure's, whose parameters can't be `own`
    enum : std::uint8_t { live = 0, moved = 1, maybe = 2 };

    // A field moved out of a local that owns its value, such as `p.name`: its path of field
    // numbers. The rest of the local can still be used, and is dropped as usual, since the move
    // zeroed the field.
    struct Part {
        std::uint32_t local;
        std::vector<std::uint32_t> path;
        bool maybe;
        Span at;
    };

    // Each local's state at a point in the body. A dead state is after a `return`, `break` or
    // `continue`, which joins with nothing.
    struct State {
        std::vector<std::uint8_t> v;
        std::vector<Part> parts;
        bool dead = false;
    };

    struct Loop {
        std::uint32_t id;
        std::size_t depth;  // the scopes inside it start here
        std::vector<State> breaks, conts;
        std::size_t held;  // the borrows from inside it start here
    };

    struct Borrow {
        Local* root;
        Local* by;     // the name that's a view into it, or null for a `for` loop
        Span at;
        // A `for` loop: what it goes over, and the fields from the root to it, up to an index.
        const Expr* over = nullptr;
        std::vector<std::uint32_t> path;
        // A string's `{...}` part, which holds `over` until the string is made, instead of a loop.
        bool shown = false;
        // `by` is an arena list made from the arena `root` holds, rather than a view (D114).
        bool arena = false;
        // A closure passed to the call being worked out reads it, until the call is done (CLX-98).
        bool closure = false;
        // `by` is a `mut` view of the part at `path`, which `match mut` bound, so the root's other
        // fields are free, as a `for` loop's are (CLX-233).
        bool part = false;
        // `over` is an argument, or the receiver, of the call being worked out, which gets a view of
        // it, until the call is done (CLX-572).
        bool arg = false;
        // Nothing the checker's rules for a loop and a string know of, so a change of it is refused
        // here: a loop's separator or an end of its range, what a `match` looks at, and a place
        // reached through a `!`.
        bool looked = false;
        // A loop's separator or an end of its range, not what it goes over.
        bool aside = false;
        // A `match`'s guard is being worked out, and the arms after it look at `over` too.
        bool guard = false;
    };

    std::string_view text(Name n) const { return ctx_.names.text(n); }

    void error(Span s, std::string msg) {
        if (scan_ || muted_ || !report_) return;
        ctx_.diags.error(s, std::move(msg));
        noted_ = true;
    }

    void note(Span s, std::string msg) {
        if (noted_) ctx_.diags.note(s, std::move(msg));
    }

    // --- locals and their states -------------------------------------------------------------

    // try_emplace, which makes a node only for a new local: emplace makes one every time, to free
    // it again when the local has its number, which was a tenth of this pass (CLX-240).
    std::uint32_t id(Local* l) {
        auto [it, fresh] = ids_.try_emplace(l, static_cast<std::uint32_t>(locals_.size()));
        if (fresh) {
            locals_.push_back(l);
            moved_at_.push_back(Span{});
            reported_.push_back(false);
        }
        return it->second;
    }

    std::uint8_t get(Local* l) {
        std::uint32_t i = id(l);
        return i < st_.v.size() ? st_.v[i] : live;
    }

    void set(Local* l, std::uint8_t s) {
        std::uint32_t i = id(l);
        if (st_.v.size() <= i) st_.v.resize(i + 1, live);
        st_.v[i] = s;
    }

    static State join(const State& a, const State& b) {
        if (a.dead) return b;
        if (b.dead) return a;
        State r;
        r.v.resize(std::max(a.v.size(), b.v.size()), live);
        for (std::size_t i = 0; i < r.v.size(); i++) {
            std::uint8_t x = i < a.v.size() ? a.v[i] : live;
            std::uint8_t y = i < b.v.size() ? b.v[i] : live;
            r.v[i] = x == y ? x : maybe;
        }
        for (const Part& p : a.parts) {
            const Part* other = find_part(b, p);
            r.parts.push_back({p.local, p.path, p.maybe || !other || other->maybe, p.at});
        }
        for (const Part& p : b.parts) {
            if (!find_part(a, p)) r.parts.push_back({p.local, p.path, true, p.at});
        }
        return r;
    }

    static const Part* find_part(const State& s, const Part& p) {
        for (const Part& x : s.parts) {
            if (x.local == p.local && x.path == p.path) return &x;
        }
        return nullptr;
    }

    // Whether one path is the start of the other: then they share memory.
    static bool overlap(const std::vector<std::uint32_t>& a, const std::vector<std::uint32_t>& b) {
        std::size_t n = std::min(a.size(), b.size());
        for (std::size_t i = 0; i < n; i++) {
            if (a[i] != b[i]) return false;
        }
        return true;
    }

    static bool starts_with(const std::vector<std::uint32_t>& path, const std::vector<std::uint32_t>& prefix) {
        return prefix.size() <= path.size() && overlap(path, prefix);
    }

    void clear_parts(Local* l, const std::vector<std::uint32_t>& under) {
        std::uint32_t i = id(l);
        auto& ps = st_.parts;
        ps.erase(std::remove_if(ps.begin(), ps.end(), [&](const Part& p) { return p.local == i && starts_with(p.path, under); }),
                 ps.end());
    }

    static State join(State s, const std::vector<State>& more) {
        for (const State& m : more) s = join(s, m);
        return s;
    }

    static State dead_state() {
        State s;
        s.dead = true;
        return s;
    }

    void declare(Local* l) {
        scopes_.back().push_back(l);
        set(l, live);
        clear_parts(l, {});
    }

    void end_scope() {
        while (!scope_views_.empty() && scope_views_.back().depth >= scopes_.size()) scope_views_.pop_back();
        scopes_.pop_back();
    }

    // The locals of the scopes from `from` inward that may still hold a value, innermost first:
    // what's dropped when leaving them. One that may have moved is zeroed when it moves, so
    // dropping it is safe either way.
    Slice<Local*> drops_from(std::size_t from) {
        if (scan_ || st_.dead) return {};
        std::vector<Local*> out;
        for (std::size_t s = scopes_.size(); s-- > from;) {
            for (auto it = scopes_[s].rbegin(); it != scopes_[s].rend(); ++it) {
                Local* l = *it;
                if (!owns_local(l) || copyable(l->type)) continue;
                std::uint8_t x = get(l);
                if (x == moved) continue;
                if (x == maybe) l->clear_on_move = true;
                out.push_back(l);
            }
        }
        return ctx_.arena.copy(out);
    }

    Local* make_hidden(Expr* v) {
        auto* l = ctx_.arena.make<Local>();
        l->type = v->type;
        l->span = v->span;
        l->owns = true;
        return l;
    }

    // --- uses ----------------------------------------------------------------------------------

    std::string name_of(const Local* l) const { return q(text(l->name)); }

    // Reading or changing the place at `path` in `l`, which must hold a value there.
    void use(Expr* e, Local* l, const std::vector<std::uint32_t>& path = {}) {
        std::uint8_t x = get(l);
        std::uint32_t i = id(l);
        if (x != live) {
            if (!reported_[i] && !scan_ && !muted_ && report_) {
                reported_[i] = true;
                Span at = moved_at_[i];
                if (at.file == e->span.file && at.begin == e->span.begin) {
                    // Moved where it's used, in a loop: the next pass finds it gone.
                    error(e->span, name_of(l) + " is moved here on every pass through the loop, so the next pass can't "
                                                "use it; move a copy with " + q(std::string(text(l->name)) + ".copy()") +
                                                ", or give it a new value before the loop comes around");
                } else {
                    error(e->span, name_of(l) + (x == moved ? " was moved, so it can't be used here"
                                                            : " might have been moved, so it can't be used here"));
                    note(at, "it's moved here");
                }
            }
            set(l, live);  // one error for each move
            return;
        }
        for (const Part& p : st_.parts) {
            if (p.local != i || !overlap(p.path, path)) continue;
            std::string part = q(path_text(l, p.path));
            error(e->span, part + (p.maybe ? " might have been moved" : " was moved") + ", so " +
                               (path.size() < p.path.size() ? q(path_text(l, path)) : part) + " can't be used here");
            note(p.at, "it's moved here");
            clear_parts(l, p.path);
            return;
        }
    }

    // `p.a.b`, from a local and a path of field numbers.
    std::string path_text(const Local* l, const std::vector<std::uint32_t>& path) const {
        std::string s(text(l->name));
        const Type* t = l->type;
        for (std::uint32_t k : path) {
            if (t->kind == TypeKind::tuple) {
                s += "." + std::to_string(k);
                t = t->elems[k];
            } else {
                s += "." + std::string(text(t->item->fields[k].name));
                t = t->item->fields[k].resolved;
            }
        }
        return s;
    }

    void move(Expr* e, Local* l) {
        if (l->type->arena_list) {
            error(e->span, name_of(l) + " is an `ArenaList`, which can't move, since it stays with the arena it was made "
                                        "from; pass it on as a view or `mut`, or make a `List` of it with `to_list()`");
            return;
        }
        if (!owns_local(l)) {
            cant_move(e, l);
            return;
        }
        if (const Borrow* b = borrowed(l)) {
            if (b->closure) {
                closure_reads(e, b);
                return;
            }
            if (b->arg) {
                argument_views(e, b);
                return;
            }
            if (b->by && b->arena) {
                error(e->span, "can't move " + name_of(l) + " while " + name_of(b->by) + " holds memory from it");
                note(b->at, name_of(b->by) + " is made from " + (b->over ? q(place_text(b->over)) : name_of(l)) + " here");
            } else if (b->by) {
                error(e->span, "can't move " + name_of(l) + " while " + name_of(b->by) + " is a view into it");
                note(b->at, name_of(b->by) + " is a view into " + name_of(l) + " here");
            } else {
                error(e->span, "can't move " + name_of(l) + still_read(b, b->path.empty() ? "it" : q(place_text(b->over))));
            }
            return;
        }
        set(l, moved);
        moved_at_[id(l)] = e->span;
        e->moves = true;
        // A `var` that may hold a view gives the bytes an owner where it moves (CLX-310).
        e->own_view = !scan_ && var_views_.count(l);
    }

    // A pattern takes the whole value of `l`, `e`, apart.
    void take(Local* l, Expr* e) {
        Span at = e->span;
        if (!scan_) {
            e->changes = true;
            changed(l);
        }
        if (const Borrow* b = borrowed(l)) {
            error(at, "can't take " + name_of(l) + " apart" +
                          (b->arg && b->part ? " in a call that changes " + q(place_text(b->over))
                           : b->arg          ? argument_after(b)
                           : b->by && b->arena ? " while " + name_of(b->by) + " holds memory from it"
                           : b->by           ? " while " + name_of(b->by) + " is a view into it"
                           : still_read(b, b->path.empty() ? "it" : q(place_text(b->over)))));
            return;
        }
        set(l, moved);
        moved_at_[id(l)] = at;
    }

    // In generic code, a parameter's values move unless it's `Copy`.
    static std::string copy_hint(const Type* t) {
        if (t && t->kind == TypeKind::param) return ", or give " + q(t->name) + " the bound `Copy`";
        return "";
    }

    void cant_move(Expr* e, Local* l) {
        std::string n(text(l->name));
        std::string hint = copy_hint(l->type);
        auto it = view_of_.find(l);
        ViewOf why = it == view_of_.end() ? ViewOf::none : it->second;
        if (auto f = found_.find(l); f != found_.end() && (why == ViewOf::part || why == ViewOf::mut_part)) {
            // A value `m.find(k)` found, which stays in the map (CLX-228).
            error(e->span, q(n) + " is a view of the value in " + q(f->second) + ", so it can't be moved; move a copy with " +
                               q(n + ".copy()") + ", or take the value out with " + q(f->second + ".remove(key)") + hint);
            return;
        }
        switch (why) {
            case ViewOf::capture:
                error(e->span, q(n) + " is what the closure reads from the code around it, where it is, so it can't be "
                                   "moved; move a copy with " + q(n + ".copy()") + hint);
                break;
            case ViewOf::read_param:
                // A closure reads what it captures where it is, so it's only ever called (CLX-98).
                if (l->type && l->type->call && (l->type->kind == TypeKind::param || l->type->kind == TypeKind::closure)) {
                    error(e->span, q(n) + " is a closure or a function the caller passed, which can only be called, or "
                                       "passed on to a parameter with an `Fn` or `FnMut` bound");
                    break;
                }
                if (closure_) {
                    error(e->span, q(n) + " is what the closure is given to read, so it can't be moved; move a copy with " +
                                       q(n + ".copy()") + hint);
                    break;
                }
                error(e->span, q(n) + " is a view of the caller's value, so it can't be moved; take it as " +
                                   q(n + ": own " + std::string(l->type->name)) + ", or move a copy with " +
                                   q(n + ".copy()") + hint);
                break;
            case ViewOf::mut_param:
                error(e->span, q(n) + " is a `mut` view of the caller's value, so it can't be moved; move a copy with " +
                                   q(n + ".copy()") + hint);
                break;
            case ViewOf::element:
                error(e->span, q(n) + " is an element the loop looks at, so it can't be moved; move a copy with " +
                                   q(n + ".copy()") + hint);
                break;
            case ViewOf::mut_element:
                error(e->span, q(n) + " is a `mut` view of an element, so it can't be moved; move a copy with " +
                                   q(n + ".copy()") + ", or take the element out of the list" + hint);
                break;
            case ViewOf::mut_part: {
                auto d = part_of_.find(l);
                std::string whole = d == part_of_.end() ? "the value matched" : q(d->second);
                error(e->span, q(n) + " is a `mut` view of a part of " + whole + ", so it can't be moved; move a copy with " +
                                   q(n + ".copy()") + ", or match without `mut` to take the value apart" + hint);
                break;
            }
            default: {
                auto d = part_of_.find(l);
                std::string whole = d == part_of_.end() ? "the value matched" : q(d->second);
                error(e->span, q(n) + " is part of " + whole + ", which can't be taken apart here, so " + q(n) +
                                   " can't be moved; move a copy with " + q(n + ".copy()") + hint);
                break;
            }
        }
    }

    // What keeps `l` from moving, or the part of it at `path` when that's given. A `for` loop over
    // a field keeps only that field, what holds it and what's in it.
    const Borrow* borrowed(const Local* l, const std::vector<std::uint32_t>* path = nullptr) const {
        for (const Borrow& b : borrows_) {
            if (b.root != l) continue;
            if (path && (!b.by || b.arena || b.part)) {
                std::size_t n = std::min(path->size(), b.path.size());
                if (!std::equal(path->begin(), path->begin() + static_cast<std::ptrdiff_t>(n), b.path.begin())) continue;
            }
            return &b;
        }
        return nullptr;
    }

    // Why a loop, a string or a `match` keeps `it` as it is, for the end of a message.
    std::string still_read(const Borrow* b, const std::string& it) const {
        if (b->shown) {
            return " after " + q("{" + place_text(b->over) + "}") +
                   " in the same string, which shows it as it is once every part is worked out; work this part out first, into a variable";
        }
        if (b->guard) return " in a guard: the `match` still looks at " + it + " for the arms after it";
        return std::string(" while a `for` loop ") + (b->aside ? "looks at " : "goes over ") + it;
    }

    // The fields from a place's root to its first index or `!`, as the checker's loop rule counts them.
    static std::vector<std::uint32_t> field_path(const Expr* e) {
        std::vector<std::uint32_t> path;
        for (; e->kind == ExprKind::field || e->kind == ExprKind::index || e->kind == ExprKind::unwrap; e = e->lhs) {
            if (e->kind == ExprKind::field) path.push_back(e->field_index);
            else path.clear();
        }
        std::reverse(path.begin(), path.end());
        return path;
    }

    // Whether a place is reached through a `!`, as `o.x!.names` is.
    static bool through_unwrap(const Expr* e) {
        for (; !is_local_name(e); e = e->lhs) {
            if (e->kind == ExprKind::unwrap) return true;
        }
        return false;
    }

    // A change to the place `e`, at `path` in `l`. A rule for what a `for` loop goes over is the
    // checker's, and so is `match mut`'s.
    void check_change(Local* l, const Expr* e, const std::vector<std::uint32_t>& path) {
        for (const Borrow& b : borrows_) {
            if (b.root != l) continue;
            if (b.looked) {
                if (!overlap(b.path, path)) continue;
                std::string what = place_text(e), over = place_text(b.over);
                error(e->span, q(what) + " can't be changed" + still_read(&b, over == what ? "it" : q(over)));
                return;
            }
            if (!b.by || b.arena || b.part) continue;
            viewed(b, l, e->span);
            return;
        }
    }

    void viewed(const Borrow& b, const Local* l, Span at) {
        std::string msg = name_of(l) + " can't be changed while " + name_of(b.by) + " is a view into it";
        if (found_.count(b.by)) msg += ". The view lasts until the end of its block, even after its last use";
        error(at, std::move(msg));
        note(b.at, name_of(b.by) + " is a view into " + name_of(l) + " here");
    }

    // A closure that changes `l`, given to what's being worked out, which may call it at once. It
    // may read the field a loop looks at while it changes a different field.
    void closure_changes(Expr* closure, Local* l) {
        std::vector<std::vector<std::uint32_t>> paths;
        for (const Borrow& b : borrows_) {
            if (b.root != l || b.arena || b.part || b.closure || (!b.by && !b.looked)) continue;
            if (paths.empty()) {
                for (const Expr* place : closure->item->capture_writes) {
                    if (place_root(place) == l) paths.push_back(field_path(place));
                }
            }
            bool reaches = paths.empty();
            for (const auto& p : paths) reaches = reaches || overlap(b.by && b.over ? field_path(b.over) : b.path, p);
            if (!reaches) continue;
            if (b.by) {
                viewed(b, l, closure->span);
            } else {
                std::string over = q(place_text(b.over));
                error(closure->span, name_of(l) + " can't be changed" + still_read(&b, over == name_of(l) ? "it" : over));
            }
            break;
        }
        changed(l);
    }

    // How a place is written, for messages: `p.name`, `xs[...]`.
    std::string place_text(const Expr* e) const {
        switch (e->kind) {
            case ExprKind::name: return std::string(text(e->path.parts[0]));
            case ExprKind::self: return "self";
            case ExprKind::field:
                return place_text(e->lhs) + "." + (e->is_tuple_index ? std::to_string(e->parts->tuple_index) : std::string(text(e->member)));
            case ExprKind::index: return place_text(e->lhs) + (e->box_value ? ".value" : e->map_find ? ".find(...)" : "[...]");
            case ExprKind::unwrap: return place_text(e->lhs) + "!";
            default: return "...";
        }
    }

    // --- functions and blocks --------------------------------------------------------------------

    void body(Item* f) {
        self_ = f;
        st_ = State{};
        scopes_.clear();
        loops_.clear();
        borrows_.clear();
        scope_views_.clear();
        temp_views_.clear();
        stmt_changes_.clear();
        stmt_depth_ = 0;
        scopes_.emplace_back();
        for (Param& p : f->params) {
            Local* l = p.local;
            if (!l) continue;
            l->owns = p.mode == ParamMode::own;
            view_of_[l] = p.mode == ParamMode::own ? ViewOf::none
                          : p.mode == ParamMode::mut ? ViewOf::mut_param
                                                     : ViewOf::read_param;
            declare(l);
        }
        Type* r = f->result_type && f->result_type->is_result ? f->result_type->args[0] : f->result_type;
        bool value = r && r->kind != TypeKind::unit && r->kind != TypeKind::never;
        // The parameters are in the body's scope, so its end drops the `own` ones.
        block(f->body, value ? Use::consume : Use::view, false);
        scopes_.clear();
    }

    void block(Block* b, Use u, bool new_scope = true) {
        if (new_scope) scopes_.emplace_back();
        std::vector<Stmt*> lets;
        for (Stmt* s : b->stmts) {
            stmt(s);
            if (scan_ && is_pattern_let(s)) lets.push_back(s);
        }
        if (b->tail) expr(b->tail, u);
        if (scan_) {
            // A later `let` can take apart what an earlier one bound, so the last goes first.
            for (auto it = lets.rbegin(); it != lets.rend(); ++it) decide_let(*it);
        }
        b->drops = drops_from(scopes_.size() - 1);
        unborrow_scope();
        end_scope();
    }

    static bool is_pattern_let(const Stmt* s) {
        return s->kind == StmtKind::let && (s->else_ || s->else_block || s->pattern->kind != PatternKind::binding) &&
               !(s->pattern->kind == PatternKind::wildcard && !s->else_ && !s->else_block);
    }

    // --- statements ----------------------------------------------------------------------------

    // A statement, or a condition, whose temporaries the emitter drops when it ends, as `full` and
    // `condition_expr` do. The parts of text they hold stay views unless the text's local moved or
    // changed anywhere in it (CLX-293).
    template <class F>
    void framed(F walk) {
        std::size_t temps = temp_views_.size(), changes = stmt_changes_.size();
        stmt_depth_++;
        walk();
        stmt_depth_--;
        for (std::size_t i = temps; i < temp_views_.size(); i++) {
            for (std::size_t k = changes; k < stmt_changes_.size(); k++) {
                if (stmt_changes_[k] == temp_views_[i].root) temp_views_[i].parts->view_parts = false;
            }
        }
        temp_views_.resize(temps);
        if (stmt_depth_ == 0) stmt_changes_.clear();
    }

    void stmt(Stmt* s) {
        framed([&] { stmt_kind(s); });
    }

    void condition(Expr* c) {
        framed([&] { expr(c, Use::view); });
    }

    void stmt_kind(Stmt* s) {
        switch (s->kind) {
            case StmtKind::let: let(s); break;
            case StmtKind::assign: assign(s); break;
            case StmtKind::expr: expr(s->value, Use::view); break;
            case StmtKind::return_:
            case StmtKind::fail:
                if (scan_ && calls_itself(s->value)) turns_.insert(loop_scan_.begin(), loop_scan_.end());
                if (s->value) leave_with(s->value, 0);
                s->drops = drops_from(0);
                st_ = dead_state();
                break;
            case StmtKind::break_:
            case StmtKind::continue_: {
                Loop* l = find_loop(s->loop_id);
                if (s->value) leave_with(s->value, l ? l->held : borrows_.size());
                if (l) {
                    s->drops = drops_from(l->depth);
                    (s->kind == StmtKind::break_ ? l->breaks : l->conts).push_back(st_);
                }
                st_ = dead_state();
                break;
            }
            case StmtKind::while_: while_loop(s); break;
            case StmtKind::for_: for_loop(s); break;
            default: break;
        }
    }

    // The value of a `return`, `fail` or `break`, which leaves the calls whose borrows start at
    // `from`: they're never made, so it can move what their arguments look at.
    void leave_with(Expr* v, std::size_t from) {
        auto first = borrows_.begin() + static_cast<std::ptrdiff_t>(from);
        if (std::none_of(first, borrows_.end(), [](const Borrow& b) { return b.arg; })) {
            expr(v, Use::consume);
            return;
        }
        std::vector<Borrow> all = borrows_;
        borrows_.erase(std::remove_if(first, borrows_.end(), [](const Borrow& b) { return b.arg; }), borrows_.end());
        expr(v, Use::consume);
        borrows_ = std::move(all);
    }

    Loop* find_loop(std::uint32_t id) {
        for (auto it = loops_.rbegin(); it != loops_.rend(); ++it) {
            if (it->id == id) return &*it;
        }
        return nullptr;
    }

    void let(Stmt* s) {
        Pattern* p = s->pattern;
        bool has_else = s->else_ || s->else_block;
        if (!has_else && p->kind == PatternKind::binding) {
            expr(s->value, Use::consume);
            if (s->local) {
                s->local->owns = true;
                declare(s->local);
                if (scan_) {
                    given(s->local, s->value);
                    if (s->is_var && !loop_scan_.empty() && starts_empty(s->value)) {
                        starts_[loop_scan_.back()].push_back(s->local);
                    }
                } else {
                    keep_parts(s->value, p, s->local);
                    split_first(s->value, s->local);
                    if (list_literal(s->value)) {
                        // Nothing moves or changes it, so its elements needn't outlive its scope.
                        s->value->stays = !s->local->is_var && !touched(s->local);
                        s->local->stack_parts = s->value->stays ? s->value : nullptr;
                    }
                    var_views(s->local);
                }
                // An arena list holds its arena until its scope ends (D114).
                Expr* v = s->value;
                if (s->local->type->arena_list && v->kind == ExprKind::call && v->bmethod == BMethod::arena_list && !scan_) {
                    if (Local* root = place_root(v->callee->lhs)) {
                        borrows_.push_back({root, s->local, s->span, v->callee->lhs, field_path(v->callee->lhs), false, true});
                        borrow_scopes_.push_back(scopes_.size());
                    }
                }
            }
            return;
        }
        if (!has_else && p->kind == PatternKind::wildcard) {
            expr(s->value, Use::consume);
            s->drop_value = !copyable(s->value->type);
            return;
        }
        Expr* v = s->value;
        Local* root = place_root(v);
        Local* hidden = nullptr;
        // `let p = mut place else` (CLX-245): the names are `mut` views of its parts, so it's never
        // taken apart.
        bool by_mut = s->by_mut && root;
        if (by_mut) {
            expr(v, Use::change);
        } else if (root) {
            expr(v, Use::view);
        } else {
            expr(v, Use::consume);
            if (!copyable(v->type)) {
                if (!s->hidden) s->hidden = make_hidden(v);
                hidden = s->hidden;
                if (!scan_) declare(hidden);
            }
        }
        if (has_else) {
            // The other way runs when the pattern doesn't match, and leaves.
            State before = st_;
            if (s->else_block) block(s->else_block, Use::view);
            else expr(s->else_, Use::view);
            st_ = before;
        }
        if (scan_) {
            bind(p, false, nullptr, "");
            return;
        }
        bool whole = root && is_local_name(v) && owns_local(root);
        if (s->consumes && s->is_var && !whole && !hidden) {
            // A `var` changes, so it can't be a view, and this value can't be taken apart.
            std::string at = place_text(v);
            if (v->kind == ExprKind::index && v->map_find) {
                // What `m.find(k)` found stays in the map (CLX-228).
                std::string m = place_text(v->lhs);
                error(p->span, "a `var` owns its value, and what " + q(at) + " finds stays in " + q(m) + "; change it there with " +
                                   q("let v = mut " + m + ".find(key) else { ... }") + ", or take it out with " +
                                   q(m + ".remove(key)"));
                bind(p, true, nullptr, at);
                return;
            }
            error(p->span, "a `var` owns its value, and " + q(at) + " can't be taken apart here; " +
                               (s->let_unwraps ? "take the value out with " + q(at + ".take()") + ", or change a copy, from "
                                               : "change a copy, from ") +
                               q(at + ".copy()"));
            bind(p, true, nullptr, at);
            return;
        }
        s->consumes = !by_mut && s->consumes && (whole || hidden);
        if (s->consumes) take(whole ? root : hidden, v);
        bind(p, s->consumes, s->consumes || !root ? nullptr : root, place_text(v), by_mut ? ViewOf::mut_part : ViewOf::part, v);
        if (!by_mut) keep_parts(v, p);
    }

    // --- text parts a `let` keeps as views (CLX-293) --------------------------------------------
    //
    // `let fields = line.split(",")`, `let t = s.trim()` and `let (a, b) = s.split_once(" ") ?? ...`
    // keep parts of some text. They're copies, as anything kept in a variable is, unless the scan
    // finds that nothing moves them and the text stays as it is for the whole function: then they
    // can be views of it, as a `for` loop's parts are, with nothing copied. A view frees nothing,
    // and a copy of it copies its bytes, so the names are dropped and copied as before.

    // The text `e` makes parts of: a slice of a `String`, or `trim` and its kin on one; or
    // `split`, `lines`, `split_whitespace` or `split_once` on any text, through `??` or `!`.
    static Expr* text_of_parts(Expr*& e) {
        if (e->kind == ExprKind::binary && e->op == Op::coalesce) e = e->lhs;
        else if (e->kind == ExprKind::unwrap) e = e->lhs;
        if (!e->type) return nullptr;
        if (e->kind == ExprKind::slice) return e->type->kind == TypeKind::string ? e->lhs : nullptr;
        if (e->kind != ExprKind::call || e->call != CallKind::builtin_method) return nullptr;
        Expr* text = e->callee->lhs;
        if (!text || !text->type || (text->type->kind != TypeKind::string && text->type->kind != TypeKind::str)) return nullptr;
        switch (e->bmethod) {
            case BMethod::text_trim: case BMethod::text_trim_start: case BMethod::text_trim_end: case BMethod::trim_prefix:
            case BMethod::trim_suffix:
                return e->type->kind == TypeKind::string ? text : nullptr;
            case BMethod::split: case BMethod::lines: case BMethod::split_whitespace: case BMethod::split_once: return text;
            default: return nullptr;
        }
    }

    // The text a part is of, when `e` is a slice of text, or `trim` or its kin.
    static Expr* part_base(Expr* e) {
        if (e->kind == ExprKind::slice) return e->type && e->type->kind != TypeKind::list ? e->lhs : nullptr;
        if (e->kind != ExprKind::call || e->call != CallKind::builtin_method) return nullptr;
        switch (e->bmethod) {
            case BMethod::text_trim: case BMethod::text_trim_start: case BMethod::text_trim_end: case BMethod::trim_prefix:
            case BMethod::trim_suffix:
                return e->callee->lhs;
            default: return nullptr;
        }
    }

    // The local `text` is in, through parts of parts; or null, with `*lasting` when it's a literal's
    // or a constant's, which lasts as long as the program.
    static Local* text_root(Expr* text, bool* lasting) {
        while (Expr* b = part_base(text)) text = b;
        *lasting = false;
        if (Local* r = place_root(text)) return r;
        bool constant = (text->kind == ExprKind::name || text->kind == ExprKind::field) && text->ref == Ref::const_;
        bool literal = text->kind == ExprKind::string_lit && text->parts->interpolations.empty();
        *lasting = (constant || literal) && text->type && text->type->kind == TypeKind::str;
        return nullptr;
    }

    // The place `e` reads, where it is, once what comes after it is worked out: itself, or the text
    // a part is of. Null for a new value, and for what lasts as long as the program.
    static const Expr* read_later(Expr* e) {
        while (Expr* b = part_base(e)) e = b;
        return place_root(e) ? e : nullptr;
    }

    // The names a pattern binds, or false when one can change, as a `mut` or a `var` can.
    static bool names_of(const Pattern* p, std::vector<const Local*>& out) {
        if (!p) return true;
        switch (p->kind) {
            case PatternKind::binding:
                if (p->is_mut || !p->local || p->local->is_var) return false;
                out.push_back(p->local);
                return true;
            case PatternKind::wildcard: return true;
            case PatternKind::tuple:
            case PatternKind::variant:
                for (const Pattern* x : p->elems) {
                    if (!names_of(x, out)) return false;
                }
                return true;
            default: return false;
        }
    }

    bool touched(const Local* l) const { return touched_.count(l) || moved_any_.count(l); }

    // A `let` or `if let` of `v` to the pattern `p`, or to the one name `single` of a plain `let`,
    // just bound: when `v` makes parts of text, they're views of it, unless the scan saw a name
    // moved, or a name can change. A move or a change of the text's local while the names are in
    // scope makes them copies again (`changed`). That local is in scope where the parts are made,
    // so it lasts at least as long as the names do.
    void keep_parts(Expr* v, const Pattern* p, const Local* single = nullptr) {
        Expr* made = v;
        Expr* text = text_of_parts(made);
        if (!text) return;
        made->view_parts = false;
        std::vector<const Local*> names;
        if (single) {
            if (single->is_var) return;
            names.push_back(single);
        } else if (!names_of(p, names)) {
            return;
        }
        for (const Local* l : names) {
            if (touched(l)) return;
        }
        bool lasting = false;
        Local* root = text_root(text, &lasting);
        if (!root && !lasting) return;
        made->view_parts = true;
        if (root) scope_views_.push_back({made, root, scopes_.size()});
    }

    // A plain `let` of `text.split(sep)` to `l`, whose list the function only indexes by literals,
    // to look at parts: the split stops after the last part those reach (CLX-309). Its list is
    // the whole one's first parts, or all of it when there are fewer, so an index past the end
    // fails as it did, with the same length. Nothing moves the list or any of it, so where it's
    // at most 16 parts, its elements can be on the stack (CLX-314).
    void split_first(Expr* v, Local* l) {
        if (v->kind != ExprKind::call || v->call != CallKind::builtin_method || v->bmethod != BMethod::split) return;
        if (v->parts->split_first) v->add(ctx_.arena).split_first = 0;
        l->stack_parts = nullptr;
        if (l->is_var || whole_.count(l) || touched(l)) return;
        auto it = indexed_.find(l);
        if (it == indexed_.end()) return;
        v->add(ctx_.arena).split_first = it->second;
        if (it->second <= kStackParts) l->stack_parts = v;
    }

    // As `FEW_PARTS` in calx_text.c, the most `cx_text_split_into` takes.
    static constexpr std::uint32_t kStackParts = 16;

    // --- a `var` String that holds a view (CLX-310) ----------------------------------------------
    //
    // `var path = parts[1].copy()`, then `path = path[..q]`, copies the line's bytes once for the
    // var and again for its part. A var that's never changed in place, read by a closure or taken
    // apart can hold a view instead, as a `let`'s part can: of text in a local that nothing moves
    // or changes in the function and that was in scope where the var was declared, so it outlives
    // the var. A part of the var itself is a view while the var holds one, and a copy while it owns
    // its bytes, which the assignment frees; any other value it's given it owns, as before. Where
    // the var moves, a view's bytes are copied into a string of its own, so it can outlive the
    // text. A view frees nothing and its copy copies the bytes, so drops and copies are as before.

    // From the scan: a value given to `l`, as it's declared or assigned to.
    void given(const Local* l, Expr* v) {
        if (l->is_var && l->type && l->type->kind == TypeKind::string && v) var_values_[l].push_back(v);
    }

    // The local `x` is in, where it's a String in a local through fields, list, array and map
    // elements and optionals, whose bytes stay where they are while the local doesn't change.
    static Local* stable_root(Expr* x) {
        for (int hops = 0; x && hops < 32; hops++) {
            switch (x->kind) {
                case ExprKind::name: return x->ref == Ref::local ? x->local : nullptr;
                case ExprKind::field:
                    if (x->ref == Ref::variant || x->ref == Ref::const_ || x->has_bits || !x->lhs || x->lhs->ref == Ref::type) return nullptr;
                    x = x->lhs;
                    break;
                case ExprKind::index: {
                    if (x->from_index || x->box_value || !x->lhs->type) return nullptr;
                    TypeKind k = x->lhs->type->kind;
                    if (k != TypeKind::list && k != TypeKind::array && k != TypeKind::map) return nullptr;
                    x = x->lhs;
                    break;
                }
                case ExprKind::unwrap: x = x->lhs; break;
                default: return nullptr;
            }
        }
        return nullptr;
    }

    // Whether text in `r` stays as it is, where it is, for the whole function and outlives `var`,
    // which is being declared: `r` is a name that can't change, nothing moves or changes it, and
    // it's in scope here.
    bool outlasts(const Local* r, const Local* var) const {
        if (!r || r == var || r->is_var || touched(r) || kept_whole_.count(r)) return false;
        auto v = view_of_.find(r);
        // Views that can't change while they're in scope; not `mut` ones, nor a closure's captures.
        if (v != view_of_.end() && v->second != ViewOf::none && v->second != ViewOf::read_param && v->second != ViewOf::element &&
            v->second != ViewOf::part) {
            return false;
        }
        for (const auto& scope : scopes_) {
            for (const Local* x : scope) {
                if (x == r) return true;
            }
        }
        return false;
    }

    // The real walk, at the `var` `l` just declared: whether it can hold a view, and if so, which
    // of the values the scan saw it given are views, and which are parts of it.
    void var_views(Local* l) {
        var_views_.erase(l);
        auto it = var_values_.find(l);
        if (it == var_values_.end() || !l->is_var || kept_whole_.count(l)) return;
        // Only a var given a view needs its parts and moves looked at.
        std::vector<Expr*> views, own_parts;
        for (Expr* v : it->second) {
            if (v->parts->part_of_var) v->add(ctx_.arena).part_of_var = nullptr;
            if (v->kind == ExprKind::call && v->call == CallKind::builtin_method && v->bmethod == BMethod::copy) {
                Expr* x = v->callee->lhs;
                v->view_parts = false;
                if (x->type && x->type->kind == TypeKind::string && outlasts(stable_root(x), l)) views.push_back(v);
                continue;
            }
            Expr* text = part_base(v);
            if (!text || !v->type || v->type->kind != TypeKind::string) continue;
            while (Expr* b = part_base(text)) text = b;
            Local* r = stable_root(text);
            if (r == l) own_parts.push_back(v);
            else if (outlasts(r, l)) views.push_back(v);
        }
        if (views.empty()) return;
        for (Expr* v : views) v->view_parts = true;
        for (Expr* v : own_parts) v->add(ctx_.arena).part_of_var = l;
        var_views_.insert(l);
    }

    // A part of text, `e`, kept in a temporary for the statement: a view, unless its text's local
    // moves or changes anywhere in the statement, which the statement's end looks at. One a
    // `mut` argument before it changes counts, since the call changes it while it reads the part.
    void temp_part(Expr* e) {
        Expr* text = part_base(e);
        if (!text) return;
        bool lasting = false;
        Local* root = text_root(text, &lasting);
        e->view_parts = lasting || (root && stmt_depth_ > 0);
        if (root && e->view_parts) temp_views_.push_back({e, root, 0});
    }

    // A move or a change of `l`, or of a part of it: the views of its text that are in scope go
    // back to being copies, and the statement notes it for the views its temporaries hold. A
    // change through a `mut` view of a part is a change of what it's a view of.
    void changed(Local* l) {
        for (int hops = 0; l && hops < 16; hops++) {
            if (stmt_depth_ > 0) stmt_changes_.push_back(l);
            for (LiveView& v : scope_views_) {
                if (v.root == l) v.parts->view_parts = false;
            }
            Local* of = nullptr;
            for (const Borrow& b : borrows_) {
                if (b.by == l && b.part) of = b.root;
            }
            l = of;
        }
    }

    // Decides whether a `let` with a pattern takes its value apart: it does when one of the names
    // that isn't `Copy` is moved somewhere, or is `mut` or a `var`. A name that's a view is a copy
    // of the value it's in, in C, so one that changes has to own its value, or the value would
    // still hold what it was and free it again.
    void decide_let(Stmt* s) {
        s->consumes = !s->by_mut && binds_moved(s->pattern);
        if (s->consumes && is_local_name(s->value)) {
            moved_any_.insert(s->value->local);
            kept_whole_.insert(s->value->local);  // its names take its value as it is (CLX-310)
        }
    }

    bool binds_moved(const Pattern* p) const {
        if (!p) return false;
        if (p->kind == PatternKind::binding) {
            return p->local && !copyable(p->local->type) && (moved_any_.count(p->local) || p->is_mut || p->local->is_var);
        }
        for (const Pattern* x : p->elems) {
            if (binds_moved(x)) return true;
        }
        for (const FieldPattern& f : p->fields) {
            if (binds_moved(f.pattern)) return true;
        }
        return false;
    }

    // Declares a pattern's names. With `owns`, they own their parts of the value. Otherwise those
    // that aren't `Copy` are views into it, and `root`, the local it's part of, can't change or
    // move while they're in scope.
    void bind(Pattern* p, bool owns, Local* root, const std::string& whole, ViewOf why = ViewOf::part,
              const Expr* place = nullptr) {
        if (!p) return;
        if (p->kind == PatternKind::binding && p->local) {
            Local* l = p->local;
            l->owns = owns || copyable(l->type);
            if (!l->owns) {
                view_of_[l] = why;
                part_of_[l] = whole;
                if (place && place->kind == ExprKind::index && place->map_find) found_[l] = place_text(place->lhs);
                if (root && !scan_) {
                    Borrow b{root, l, p->span, place, {}, false};
                    if (why == ViewOf::mut_part && place) {
                        b.path = field_path(place);
                        b.part = true;
                    }
                    borrows_.push_back(b);
                }
            }
            if (!scan_) {
                declare(l);
                if (root && !l->owns) borrow_scopes_.push_back(scopes_.size());
            }
            return;
        }
        for (Pattern* x : p->elems) bind(x, owns, root, whole, why, place);
        for (FieldPattern& f : p->fields) bind(f.pattern, owns, root, whole, why, place);
    }

    // Ends the views that the innermost scope's names made.
    void unborrow_scope() {
        while (!borrow_scopes_.empty() && borrow_scopes_.back() >= scopes_.size()) {
            borrow_scopes_.pop_back();
            borrows_.pop_back();
        }
    }

    void assign(Stmt* s) {
        Expr* t = s->target;
        if (t->kind == ExprKind::name && !t->local && text(t->path.parts[0]) == "_") {
            // `_ = e` only looks at a place, and drops a new value.
            if (place_root(s->value)) {
                expr(s->value, Use::view);
            } else {
                expr(s->value, Use::consume);
                if (!scan_) s->drop_value = !copyable(s->value->type);
            }
            return;
        }
        // The indexes in what's assigned to are worked out before the value.
        bool part = !is_local_name(t) && place_root(t);
        Where w = part ? locate(t) : Where{};
        if (s->compound) {
            expr(s->value, Use::view);
            if (part) place_at(t, Use::change, w);
            else expr(t, Use::change);
            return;
        }
        expr(s->value, Use::consume);
        t->changes = true;
        if (is_local_name(t)) {
            Local* l = t->local;
            if (scan_) {
                touched_.insert(l);
                given(l, s->value);
                return;
            }
            changed(l);
            check_change(l, t, {});
            if (!copyable(l->type)) {
                // A `mut` parameter always holds the caller's value.
                std::uint8_t x = owns_local(l) ? get(l) : live;
                s->drop_old = x != moved;
                if (x == maybe) l->clear_on_move = true;
            }
            set(l, live);
            clear_parts(l, {});
            return;
        }
        if (!part) {
            expr(t, Use::change);
            return;
        }
        if (scan_) {
            touched_.insert(w.root);
            return;
        }
        Local* l = w.root;
        changed(l);
        // Assigning to a field that moved out puts a value back; inside one, it's still moved.
        std::uint32_t i = id(l);
        bool inside = false;
        for (const Part& p : st_.parts) {
            if (p.local == i && starts_with(w.path, p.path) && p.path != w.path) inside = true;
        }
        if (!inside && w.fields_only) clear_parts(l, w.path);
        use(t, l, w.path);
        check_change(l, t, w.path);
        s->drop_old = !copyable(t->type);
    }

    // --- loops -------------------------------------------------------------------------------------

    // Walks a loop: once quietly from the state before it, to find the state when it comes back
    // around, and again from the two joined, which is where every pass through it can start. The
    // body's moves and assignments decide a local's state on the way back, so twice is enough.
    // `iteration` walks from the top of the loop to its end, and returns the state there.
    template <class F>
    State walk_loop(std::uint32_t id, std::size_t depth, F iteration, State* head_out) {
        State entry = st_;
        muted_++;
        loops_.push_back({id, depth, {}, {}, borrows_.size()});
        State back = iteration();
        back = join(back, loops_.back().conts);
        loops_.pop_back();
        muted_--;
        State head = join(entry, back);
        st_ = head;
        if (head_out) *head_out = head;
        loops_.push_back({id, depth, {}, {}, borrows_.size()});
        iteration();
        State breaks = join(dead_state(), loops_.back().breaks);
        loops_.pop_back();
        return breaks;
    }

    // --- a list or a `String` made on each pass of a loop -----------------------------------------
    //
    // `var line = String()` in a loop's body, filled and dropped on each pass, would allocate and
    // free on each. Its memory waits in a hidden local of the loop's instead, for the next pass to
    // start with: a pass still starts with it empty, and leaving the loop, any way, frees it. One
    // that moves away takes its memory along, so there'd be nothing to keep.

    // A new, empty list or `String`: `List<T>()`, `String()` or `[]`.
    static bool starts_empty(const Expr* e) {
        const Type* t = e->type;
        if (!t || (t->kind != TypeKind::string && t->kind != TypeKind::list)) return false;
        if (t->boxed || t->shared || t->arena_list) return false;
        return (e->kind == ExprKind::call && e->call == CallKind::construct && e->args.empty()) ||
               (e->kind == ExprKind::array_lit && e->parts->elems.empty() && !e->parts->repeat);
    }

    // Whether the program can't tell that `l` starts with memory, as it can by asking how much room
    // it has (`Rooms`). A closure's own pass sees what it does with it.
    bool can_keep(const Local* l) const { return !moved_any_.count(l) && !l->captured && !l->shows_room; }

    // Whether `e`, what a `return` gives back, is a call of the function it's in. A release build
    // makes that a jump where nothing is left to free after it, so a loop with one keeps nothing.
    bool calls_itself(const Expr* e) const {
        if (e && e->kind == ExprKind::try_) e = e->lhs;
        return e && e->kind == ExprKind::call && e->item && e->item == self_;
    }

    // At the start of the real walk of the loop `at`: declares what holds its lists' memory, in the
    // scope around it.
    Slice<Local*> keep_from_passes(const void* at) {
        std::vector<Local*> out;
        if (auto it = starts_.find(at); kept_ && it != starts_.end() && !turns_.count(at)) {
            for (Local* l : it->second) {
                if (!can_keep(l)) continue;
                if (!l->kept_in) {
                    l->kept_in = ctx_.arena.make<Local>();
                    l->kept_in->type = l->type;
                    l->kept_in->span = l->span;
                    l->kept_in->owns = true;
                }
                declare(l->kept_in);
                out.push_back(l->kept_in);
                kept_->push_back({self_, l});
            }
        }
        return ctx_.arena.copy(out);
    }

    // The scan of a loop's body.
    template <class F>
    void scan_loop(const void* at, F body) {
        loop_scan_.push_back(at);
        body();
        loop_scan_.pop_back();
    }

    void while_loop(Stmt* s) {
        if (scan_) {
            scan_loop(s, [&] {
                condition(s->cond);
                block(s->body, Use::view);
            });
            return;
        }
        scopes_.emplace_back();
        s->keeps = keep_from_passes(s);
        State exit;
        State breaks = walk_loop(s->loop_id, scopes_.size(), [&] {
            condition(s->cond);
            exit = st_;
            block(s->body, Use::view);
            return st_;
        }, nullptr);
        st_ = join(exit, breaks);
        end_scope();
    }

    // `for x in it` over an `Iterator` (CLX-101): each pass's `next` changes `it`, or the variable
    // that holds it for the loop, and each value is the pass's own, dropped at its end unless the
    // body moves it.
    void iterator_loop(Stmt* s) {
        Expr* it = s->value;
        scopes_.emplace_back();
        Local* hidden = s->hidden;
        if (hidden) {
            expr(it, Use::consume);
            hidden->owns = true;
            if (!scan_) declare(hidden);
        }
        auto iteration = [&] {
            scopes_.emplace_back();
            expr(s->iter_next, Use::consume);
            if (s->local) {
                s->local->owns = true;
                if (!scan_) declare(s->local);
            } else {
                bind(s->pattern, true, nullptr, "");
            }
            block(s->body, Use::view);
            s->pass_drops = drops_from(scopes_.size() - 1);
            unborrow_scope();
            end_scope();
            return st_;
        };
        if (scan_) {
            scan_loop(s, iteration);
        } else {
            s->keeps = keep_from_passes(s);
            State head;
            State breaks = walk_loop(s->loop_id, scopes_.size(), iteration, &head);
            st_ = join(head, breaks);
            if (hidden) {
                std::uint8_t x = get(hidden);
                s->drop_hidden = !st_.dead && x != moved && !copyable(hidden->type);
                if (x == maybe) hidden->clear_on_move = true;
            }
        }
        end_scope();
    }

    void for_loop(Stmt* s) {
        if (s->iter_next) {
            iterator_loop(s);
            return;
        }
        Expr* it = s->value;
        // `parallel(pool) for`: the pool is read first (CLX-71).
        if (s->pool) expr(s->pool, Use::view);
        scopes_.emplace_back();
        Local* root = nullptr;
        Local* hidden = nullptr;
        if (it->kind == ExprKind::range) {
            expr(it->lhs, Use::view);
            expr(it->rhs, Use::view);
        } else if ((root = place_root(it))) {
            expr(it, s->iter_mut ? Use::change : Use::view);
        } else {
            expr(it, Use::consume);
            if (!copyable(it->type)) {
                if (!s->hidden) s->hidden = make_hidden(it);
                hidden = s->hidden;
                if (!scan_) declare(hidden);
                if (list_literal(it) && !s->is_parallel) {
                    // The loop only looks at its elements.
                    it->stays = true;
                    hidden->stack_parts = it;
                }
            }
        }
        // The separator of `s.split(sep)` is worked out after `s`, before the loop.
        if (s->text_sep) expr(s->text_sep, Use::view);
        // A zip's other list, and a range's step, after it (CLX-101).
        Local* zip_root = s->zip_with ? place_root(s->zip_with) : nullptr;
        if (s->zip_with) expr(s->zip_with, Use::view);
        if (s->step) expr(s->step, Use::view);
        // The ends of `m.range(a..b)` are worked out after `m`, before the loop (D112).
        if (s->range_of) {
            if (s->range_of->lhs) expr(s->range_of->lhs, Use::view);
            if (s->range_of->rhs) expr(s->range_of->rhs, Use::view);
        }
        // The separator and the ends are read on every pass, where they are.
        auto look = [&](Expr* x) {
            const Expr* at = x ? read_later(x) : nullptr;
            if (!at || copyable(at->type)) return;
            borrows_.push_back({place_root(at), nullptr, x->span, at, field_path(at)});
            borrows_.back().looked = borrows_.back().aside = true;
        };
        auto over = [&](Local* l, const Expr* x) {
            if (!l) return;
            borrows_.push_back({l, nullptr, x->span, x, field_path(x)});
            borrows_.back().looked = through_unwrap(x);
        };
        auto iteration = [&] {
            scopes_.emplace_back();
            std::size_t held = borrows_.size();
            over(root, it);
            over(zip_root, s->zip_with);
            look(s->text_sep);
            if (s->range_of) {
                look(s->range_of->lhs);
                look(s->range_of->rhs);
            }
            if (s->local) {
                // `for x in mut xs`: a view, even of a number, since a change goes to the element.
                s->local->owns = !s->iter_mut && copyable(s->local->type);
                if (!s->local->owns) view_of_[s->local] = s->iter_mut ? ViewOf::mut_element : ViewOf::element;
                if (!scan_) declare(s->local);
            } else {
                bind(s->pattern, false, nullptr, "", ViewOf::element);
            }
            block(s->body, Use::view);
            unborrow_scope();
            borrows_.resize(held);
            end_scope();
            return st_;
        };
        if (scan_) {
            scan_loop(s, iteration);
        } else {
            // The passes of a `parallel for` run at once, so they share nothing.
            if (!s->is_parallel) s->keeps = keep_from_passes(s);
            State head;
            State breaks = walk_loop(s->loop_id, scopes_.size(), iteration, &head);
            st_ = join(head, breaks);
            if (hidden) {
                std::uint8_t x = get(hidden);
                s->drop_hidden = !st_.dead && x != moved;
                if (x == maybe) hidden->clear_on_move = true;
            }
        }
        end_scope();
    }

    void loop_expr(Expr* e) {
        if (scan_) {
            scan_loop(e, [&] { block(e->block, Use::view); });
            return;
        }
        scopes_.emplace_back();
        e->block->keeps = keep_from_passes(e);
        st_ = walk_loop(e->parts->loop_id, scopes_.size(), [&] {
            block(e->block, Use::view);
            return st_;
        }, nullptr);
        end_scope();
    }

    // --- expressions ---------------------------------------------------------------------------------

    // A block, `if` or `match` whose value is only looked at keeps it in a temporary, so its
    // branches move their values into that.
    Use branch_use(Expr* e, Use u) {
        if (u == Use::view && !copyable(e->type)) {
            if (!scan_) e->temp = true;
            return Use::consume;
        }
        return u;
    }

    // Whether `e` is a list literal that isn't a `Box`, a `Shared` or an arena's list.
    static bool list_literal(const Expr* e) {
        const Type* t = e->type;
        return e->kind == ExprKind::array_lit && !e->parts->repeat && !e->parts->elems.empty() && t && t->kind == TypeKind::list &&
               !t->boxed && !t->shared && !t->arena_list;
    }

    void rvalue(Expr* e, Use u) {
        if (!scan_ && u == Use::view && !copyable(e->type)) {
            e->temp = true;
            e->stays = list_literal(e);
            // A part of text that's only looked at, as an argument a function reads (CLX-293).
            if (e->type->kind == TypeKind::string) temp_part(e);
        }
    }

    void expr(Expr* e, Use u) {
        if (!e) return;
        switch (e->kind) {
            case ExprKind::string_lit: {
                // A part that's a place and owns memory is held until the string is made, so the
                // parts after it can't move it.
                std::size_t held = borrows_.size();
                for (Expr* x : e->parts->interpolations) {
                    expr(x, Use::view);
                    Local* root = place_root(x);
                    if (root && !copyable(x->type)) {
                        borrows_.push_back({root, nullptr, x->span, x, field_path(x), true});
                        borrows_.back().looked = through_unwrap(x);
                    }
                }
                borrows_.resize(held);
                if (!e->parts->interpolations.empty()) rvalue(e, u);
                return;
            }
            case ExprKind::name:
            case ExprKind::self: name(e, u); return;
            case ExprKind::unary: expr(e->lhs, Use::view); return;
            case ExprKind::binary: binary(e, u); return;
            case ExprKind::range:
                expr(e->lhs, Use::view);
                expr(e->rhs, Use::view);
                return;
            case ExprKind::call: call(e, u); return;
            case ExprKind::field:
                if (e->ref == Ref::variant || e->ref == Ref::const_ || e->has_bits || !e->lhs) return;
                if (e->lhs->ref == Ref::type) return;
                project(e, u);
                return;
            case ExprKind::index:
            case ExprKind::unwrap: project(e, u); return;
            case ExprKind::slice: {
                // The text is only looked at; a `String`'s part is a new one.
                std::size_t held = borrows_.size();
                look(e->lhs);
                expr(e->rhs->lhs, Use::view);
                expr(e->rhs->rhs, Use::view);
                borrows_.resize(held);
                rvalue(e, u);
                return;
            }
            case ExprKind::try_:
                // The error path leaves the function, dropping what a `return` here would.
                expr(e->lhs, Use::consume);
                if (Slice<Local*> drops = drops_from(0); !drops.empty() || !e->parts->exit_drops.empty()) {
                    e->add(ctx_.arena).exit_drops = drops;
                }
                rvalue(e, u);
                return;
            case ExprKind::optional_field:
                expr(e->lhs, Use::view);
                if (e->type && e->type->kind == TypeKind::optional && !copyable(e->type->elem)) {
                    error(e->span, "`?.` can only read a field that's `Copy` for now; unwrap the optional first");
                }
                return;
            case ExprKind::struct_lit:
                for (FieldInit& f : e->parts->fields) expr(f.value, Use::consume);
                rvalue(e, u);
                return;
            case ExprKind::array_lit:
                for (Expr* x : e->parts->elems) expr(x, Use::consume);
                expr(e->parts->repeat, Use::view);
                rvalue(e, u);
                return;
            case ExprKind::tuple:
                for (Expr* x : e->parts->elems) expr(x, Use::consume);
                rvalue(e, u);
                return;
            case ExprKind::block:
            case ExprKind::unsafe_block: block(e->block, branch_use(e, u)); return;
            case ExprKind::if_: if_expr(e, u); return;
            case ExprKind::match: match_expr(e, u); return;
            case ExprKind::loop:
                loop_expr(e);
                rvalue(e, u);
                return;
            case ExprKind::closure:
                if (e->item) {
                    for (Local* l : e->item->captures) {
                        // Its own pass sees how it uses them, so a list it captures is needed
                        // whole (CLX-309), and a `var` it reads doesn't hold a view (CLX-310).
                        if (scan_) {
                            whole_.insert(l);
                            kept_whole_.insert(l);
                        }
                        if (!scan_) use(e, l);
                        if (std::find(e->item->changes.begin(), e->item->changes.end(), l) != e->item->changes.end()) {
                            if (scan_) touched_.insert(l);
                            else closure_changes(e, l);
                        }
                        borrows_.push_back({l, nullptr, e->span, nullptr, {}, false, false, true});
                    }
                }
                return;
            default: return;
        }
    }

    void name(Expr* e, Use u) {
        if (e->ref != Ref::local || !e->local) return;
        place(e, u);
    }

    // `a.b`, `a[i]` and `a!`: parts of a place, or of a new value.
    void project(Expr* e, Use u) {
        Expr* base = e->lhs;
        bool keep = u == Use::consume && !copyable(e->type);
        if (e->kind == ExprKind::unwrap) {
            // Keeping `opt!` moves the whole optional.
            expr(base, keep ? Use::consume : u == Use::change ? Use::change : Use::view);
            return;
        }
        if (place_root(e)) {
            place(e, u);
            return;
        }
        if (keep && e->kind == ExprKind::field) {
            // A field of a new value: the rest of it is dropped.
            expr(base, Use::consume);
            if (!scan_) e->part_move = true;
            return;
        }
        expr(base, Use::view);
        if (e->kind == ExprKind::index) expr(e->rhs, Use::view);
        if (keep) error(e->span, "can't move an element out of a new list; keep the list in a variable first");
    }

    // The local a place is in, and the path of fields to it, which stops at the first index or `!`.
    struct Where {
        Local* root = nullptr;
        std::vector<std::uint32_t> path;
        bool fields_only = true;
    };

    // Works out where a place is, and walks the indexes in it, in the order they run.
    Where locate(Expr* e) {
        std::vector<Expr*> chain;
        Expr* x = e;
        while (x->kind == ExprKind::field || x->kind == ExprKind::index || x->kind == ExprKind::unwrap) {
            chain.push_back(x);
            x = x->lhs;
        }
        Where w;
        w.root = x->local;
        for (auto it = chain.rbegin(); it != chain.rend(); ++it) {
            Expr* c = *it;
            if (c->kind == ExprKind::field && w.fields_only) {
                w.path.push_back(c->field_index);
            } else {
                w.fields_only = false;
                if (c->kind == ExprKind::index) expr(c->rhs, Use::view);
            }
        }
        return w;
    }

    // A variable, or a part of one.
    void place(Expr* e, Use u) { place_at(e, u, locate(e)); }

    void place_at(Expr* e, Use u, const Where& w) {
        Local* l = w.root;
        bool keep = u == Use::consume && !copyable(e->type);
        bool whole = is_local_name(e);
        if (scan_) {
            // Moving a field counts too: a pattern's name whose field moves must own its value.
            if (keep && (whole || w.fields_only)) moved_any_.insert(l);
            // Moving or changing any of it: text in it can't have parts a `let` keeps as views,
            // and a name that keeps parts can't be one (CLX-293).
            if (keep || u == Use::change) touched_.insert(l);
            // A `var` changed in place writes to its bytes, so it can't hold a view (CLX-310).
            if (u == Use::change) kept_whole_.insert(l);
            // A list looked at only as `l[0]`, `l[1]` and so on: how many elements those reach,
            // for a `split` to stop at; any other use needs the whole list (CLX-309).
            if (!keep && u != Use::change && e->kind == ExprKind::index && is_local_name(e->lhs) && e->lhs->local == l &&
                e->rhs->kind == ExprKind::int_lit && !e->rhs->literal->overflow && e->rhs->literal->int_value < 64) {
                std::uint32_t reach = static_cast<std::uint32_t>(e->rhs->literal->int_value) + 1;
                std::uint32_t& r = indexed_[l];
                if (reach > r) r = reach;
            } else {
                whole_.insert(l);
            }
            return;
        }
        use(e, l, w.path);
        if (u == Use::change) {
            e->changes = true;
            check_change(l, e, w.path);
        }
        if (keep || u == Use::change) changed(l);
        if (!keep) return;
        if (whole) {
            move(e, l);
            return;
        }
        Expr* base = e->lhs;
        std::string r(text(l->name));
        if (e->kind == ExprKind::index) {
            TypeKind k = base->type ? base->type->kind : TypeKind::error;
            if (e->box_value) {
                error(e->span, "can't move the value out of " + q(place_text(base)) + ", which keeps it; move a copy with `.copy()`" +
                                   copy_hint(e->type));
                return;
            }
            const char* how = k == TypeKind::list  ? "; take it out with `remove` or `swap_remove`, or move a copy with `.copy()`"
                            : k == TypeKind::deque ? "; take it out with `pop_first` or `pop_last`, or move a copy with `.copy()`"
                            : k == TypeKind::map || k == TypeKind::slot_map ? "; take it out with `remove`, or move a copy with `.copy()`"
                                                  : "; move a copy with `.copy()`";
            bool keyed = k == TypeKind::map || k == TypeKind::slot_map;
            error(e->span, std::string("can't move ") + (keyed ? "a value" : "an element") + " out of " +
                               q(place_text(base)) + how + copy_hint(e->type));
        } else if (!w.fields_only || !owns_local(l)) {
            error(e->span, "can't move " + q(place_text(e)) + " out of " + q(r) +
                               (owns_local(l) ? "" : ", a view of the caller's value") + "; move a copy with " +
                               q(place_text(e) + ".copy()") + copy_hint(e->type));
        } else if (const Borrow* b = borrowed(l, &w.path)) {
            if (b->closure) {
                closure_reads(e, b);
                return;
            }
            if (b->arg) {
                argument_views(e, b);
                return;
            }
            if (!b->by) {
                std::string over = b->path.empty() ? r : place_text(b->over);
                error(e->span, "can't move " + q(place_text(e)) + still_read(b, over == place_text(e) ? "it" : q(over)));
                return;
            }
            error(e->span, "can't move " + q(place_text(e)) + " while " + name_of(b->by) +
                               (b->arena ? " holds memory from " + q(place_text(b->over)) : " is a view into " + q(r)));
        } else {
            // A field of a local that owns its value moves out, and is zeroed.
            st_.parts.push_back({id(l), w.path, false, e->span});
            e->moves = true;
        }
    }

    void binary(Expr* e, Use u) {
        switch (e->op) {
            case Op::log_and:
            case Op::log_or: {
                expr(e->lhs, Use::view);
                State before = st_;
                expr(e->rhs, Use::view);
                st_ = join(before, st_);
                return;
            }
            case Op::coalesce: {
                Use ou = copyable(e->type) ? Use::view : Use::consume;
                expr(e->lhs, ou);
                State before = st_;
                expr(e->rhs, ou);
                st_ = join(before, st_);
                rvalue(e, u);
                return;
            }
            default: {
                std::size_t held = borrows_.size();
                look(e->lhs);
                expr(e->rhs, Use::view);
                borrows_.resize(held);
                return;
            }
        }
    }

    void call(Expr* e, Use u) {
        // What a closure passed to it reads can't move until it's done (CLX-98).
        std::size_t held = borrows_.size();
        switch (e->call) {
            case CallKind::fn:
            case CallKind::method:
            case CallKind::dyn: {
                Item* f = e->item;
                // In the order they run: the receiver, then the arguments as written.
                std::vector<Expr*> src;
                if (e->call != CallKind::fn) src.push_back(e->callee->lhs);
                for (const Arg& a : e->args) src.push_back(a.value);
                for (Expr* x : src) {
                    ParamMode m = ParamMode::read;
                    for (std::size_t i = 0; i < e->ordered_args.size() && f && i < f->params.size(); i++) {
                        if (e->ordered_args[i] == x) m = f->params[i].mode;
                    }
                    expr(x, m == ParamMode::own ? Use::consume : m == ParamMode::mut ? Use::change : Use::view);
                    if (m != ParamMode::own) hold_argument(x, m == ParamMode::mut);
                }
                break;
            }
            case CallKind::value: {
                // D122: the function value is looked at, and each argument used as its type's mode says.
                expr(e->callee, Use::view);
                const Type* ft = e->callee->type;
                for (std::size_t i = 0; i < e->args.size(); i++) {
                    auto m = static_cast<ParamMode>(ft && i < ft->modes.size() ? ft->modes[i] : 0);
                    expr(e->args[i].value, m == ParamMode::own ? Use::consume : m == ParamMode::mut ? Use::change : Use::view);
                    if (m != ParamMode::own) hold_argument(e->args[i].value, m == ParamMode::mut);
                }
                break;
            }
            case CallKind::variant:
            case CallKind::some:
                for (const Arg& a : e->args) expr(a.value, Use::consume);
                break;
            case CallKind::context: {
                // The call's result, then the text, each moved into the `Error` (CLX-95). The text is
                // worked out only if the call fails, so a place is only read, and copied then, and
                // what the rest of it moves is still there if it doesn't.
                expr(e->callee->lhs, Use::consume);
                State before = st_;
                for (const Arg& a : e->args) {
                    ExprKind k = a.value->kind;
                    bool place = k == ExprKind::name || k == ExprKind::field || k == ExprKind::index || k == ExprKind::self;
                    expr(a.value, place ? Use::view : Use::consume);
                }
                st_ = join(before, st_);
                break;
            }
            case CallKind::builtin_method: builtin_method(e); break;
            // CLX-717: `addr_of` takes its place's address where it is, and `addr_of(mut x)` may
            // change it through the pointer, as `as_mut_ptr` does.
            case CallKind::builtin:
                if (e->builtin == Builtin::assert_ && e->args.size() == 2) {
                    // The message is worked out only when it fails, and then the program ends, so
                    // what comes after has everything the message moves.
                    expr(e->args[0].value, Use::view);
                    State before = st_;
                    expr(e->args[1].value, Use::view);
                    st_ = before;
                    break;
                }
                for (const Arg& a : e->args) {
                    bool pointed = e->builtin == Builtin::addr_of && a.is_mut;
                    expr(a.value, pointed ? Use::change : Use::view);
                    if (pointed) point_at(a.value);
                }
                break;
            case CallKind::prim_static:
                // `String.from_utf8` takes the list's memory for the string.
                for (const Arg& a : e->args) {
                    if (e->prim == PrimMethod::from_utf8) expr(a.value, Use::consume);
                    else look(a.value);
                }
                break;
            case CallKind::prim_method:
                look(e->callee->lhs);
                for (const Arg& a : e->args) look(a.value);
                break;
            default:
                for (const Arg& a : e->args) expr(a.value, Use::view);
                break;
        }
        borrows_.resize(held);
        rvalue(e, u);
    }

    // A move of `l`, or a part of it, while a closure passed to the same call reads it.
    void closure_reads(Expr* e, const Borrow* b) {
        error(e->span, "can't move " + q(place_text(e)) + " while the closure before it in this call reads " +
                           q(text(b->root->name)) + "; move it in a call of its own first, or pass the closure a copy");
        note(b->at, "the closure is here");
    }

    // `x`, an argument or a receiver that's passed as a view, is looked at or changed until the call
    // is done, so an argument after it can't move it (CLX-572). One that's `Copy` and only read
    // isn't held: the emitter passes a copy of it where a later argument moves what it's in.
    void hold_argument(Expr* x, bool changes) {
        if (scan_ || !x || (!changes && copyable(x->type))) return;
        if (Local* root = place_root(x)) {
            Borrow b{root, nullptr, x->span, x, field_path(x)};
            b.arg = true;
            b.part = changes;
            borrows_.push_back(b);
        }
    }

    // A pointer to `x` is made, for unsafe code to change it through. That changes nothing yet, but
    // any call after it can change the local, if `x` is in it and not in memory it holds.
    static void point_at(Expr* x) {
        x->changes = false;
        if (x->type && x->type->kind == TypeKind::list) return;
        while (x->kind == ExprKind::field || (x->kind == ExprKind::index && x->lhs->type && x->lhs->type->kind == TypeKind::array)) x = x->lhs;
        if (x->local) x->local->addressed = true;
    }

    // An operand that's only looked at, or changed, by the call or operator being worked out.
    void look(Expr* x) {
        expr(x, Use::view);
        hold_argument(x, false);
    }

    void change(Expr* x) {
        expr(x, Use::change);
        hold_argument(x, true);
    }

    // A move of `e` after an argument of the same call that's a view of it, or of a part of it.
    void argument_views(Expr* e, const Borrow* b) {
        error(e->span, "can't move " + q(place_text(e)) + argument_after(b) +
                           (b->part ? "; move a copy with " + q(place_text(e) + ".copy()") : "; use a copy with " + q(place_text(b->over) + ".copy()")));
        note(b->at, q(place_text(b->over)) + " is used here");
    }

    // Why an argument before it keeps what's moved.
    std::string argument_after(const Borrow* b) const {
        std::string at = q(place_text(b->over));
        return b->part ? " into a call that changes " + at : " after " + at + " in the same expression, which looks at it until it's done";
    }

    // A closure passed to a method reads what it captures until the method is done (CLX-98).
    void builtin_method(Expr* e) {
        std::size_t held = borrows_.size();
        builtin_method_parts(e);
        borrows_.resize(held);
    }

    void builtin_method_parts(Expr* e) {
        Expr* recv = e->callee->lhs;
        auto arg = [&](std::size_t i) { return i < e->args.size() ? e->args[i].value : nullptr; };
        switch (e->bmethod) {
            case BMethod::push_first: case BMethod::push_last: case BMethod::replace:
                change(recv);
                expr(arg(0), Use::consume);
                return;
            case BMethod::push:
                change(recv);
                expr(arg(0), recv->type && recv->type->kind == TypeKind::list ? Use::consume : Use::view);
                return;
            case BMethod::insert: case BMethod::compute_if_absent: case BMethod::insert_first: case BMethod::insert_last: {
                // A list's index is read; a map's key and value, and a set's value, move in.
                change(recv);
                bool list = recv->type && recv->type->kind == TypeKind::list;
                expr(arg(0), list ? Use::view : Use::consume);
                if (arg(1)) expr(arg(1), Use::consume);
                return;
            }
            case BMethod::pop: case BMethod::clear: case BMethod::remove: case BMethod::swap_remove:
            case BMethod::take:
            case BMethod::swap: case BMethod::truncate: case BMethod::reserve: case BMethod::push_str:
            case BMethod::set_len: case BMethod::as_mut_ptr: case BMethod::sort: case BMethod::reverse: case BMethod::hash_add: case BMethod::trim:
            case BMethod::pop_first: case BMethod::pop_last: case BMethod::move_to_first: case BMethod::move_to_last:
            case BMethod::remove_marked: case BMethod::extend: case BMethod::list_retain: case BMethod::sort_by:
            case BMethod::sort_by_key:
                change(recv);
                for (const Arg& a : e->args) look(a.value);
                if (e->bmethod == BMethod::as_mut_ptr) point_at(recv);
                return;
            // D121: a message moves into its queue; closing an end, or joining a thread, uses it up;
            // a task moves to its thread.
            case BMethod::queue_send:
                change(recv);
                expr(arg(0), Use::consume);
                return;
            case BMethod::queue_next: case BMethod::queue_wait:
                change(recv);
                return;
            case BMethod::queue_wait_for:
                change(recv);
                look(arg(0));
                return;
            // CLX-333: a box's `into_ptr` gives its value to C, which `to_box` takes back.
            case BMethod::queue_close: case BMethod::thread_join: case BMethod::box_into_ptr:
                expr(recv, Use::consume);
                return;
            case BMethod::thread_spawn:
                expr(arg(0), Use::consume);
                return;
            // D123: closing a library uses it up.
            case BMethod::lib_open:
                look(arg(0));
                return;
            case BMethod::lib_close:
                expr(recv, Use::consume);
                return;
            case BMethod::simd_splat: case BMethod::simd_zero: case BMethod::simd_new:
            case BMethod::simd_from_halves: case BMethod::simd_load: case BMethod::simd_load_array:
            case BMethod::simd_from_bits: case BMethod::simd_shuffle: case BMethod::simd_load_u8:
            case BMethod::simd_from_u64_bytes: case BMethod::simd_from_u32_bytes:
                for (const Arg& a : e->args) look(a.value);
                return;
            default:
                look(recv);
                for (const Arg& a : e->args) look(a.value);
                return;
        }
    }

    void if_expr(Expr* e, Use u) {
        Use bu = branch_use(e, u);
        if (e->parts->let_pattern) {
            if_let(e, bu);
            return;
        }
        condition(e->cond);
        State before = st_;
        block(e->block, bu);
        State then = st_;
        st_ = before;
        if (e->parts->else_) expr(e->parts->else_, bu);
        st_ = join(then, st_);
    }

    // `if let p = v { ... } else { ... }`: a `match` with two arms, the second binding nothing.
    void if_let(Expr* e, Use bu) {
        Expr* v = e->cond;
        Local* root = place_root(v);
        // `if let p = mut place` (CLX-233): the names are `mut` views of its parts, so it's never
        // taken apart.
        bool by_mut = e->by_mut && root;
        if (scan_) {
            scopes_.emplace_back();
            bind(e->parts->let_pattern, false, nullptr, "");
            block(e->block, bu);
            end_scope();
            if (e->parts->else_) expr(e->parts->else_, bu);
            e->let_consumes = !by_mut && binds_moved(e->parts->let_pattern);
            bool whole = root && is_local_name(v);
            if (e->let_consumes && whole) {
                moved_any_.insert(root);
                kept_whole_.insert(root);  // its names take its value as it is (CLX-310)
            }
            expr(v, by_mut ? Use::change : root ? Use::view : Use::consume);
            return;
        }
        scopes_.emplace_back();
        Local* hidden = nullptr;
        if (by_mut) {
            expr(v, Use::change);
        } else if (root) {
            expr(v, Use::view);
        } else {
            expr(v, Use::consume);
            if (!copyable(v->type)) {
                if (!e->parts->hidden) e->add(ctx_.arena).hidden = make_hidden(v);
                hidden = e->parts->hidden;
                declare(hidden);
            }
        }
        State start = st_;
        bool whole = root && is_local_name(v) && owns_local(root);
        e->let_consumes = e->let_consumes && (whole || hidden);
        scopes_.emplace_back();
        if (e->let_consumes) take(whole ? root : hidden, v);
        bind(e->parts->let_pattern, e->let_consumes, e->let_consumes || !root ? nullptr : root, place_text(v),
             by_mut ? ViewOf::mut_part : ViewOf::part, v);
        if (!by_mut) keep_parts(v, e->parts->let_pattern);
        block(e->block, bu);
        e->add(ctx_.arena).let_drops = drops_from(scopes_.size() - 1);
        unborrow_scope();
        end_scope();
        State then = st_;
        st_ = start;
        if (e->parts->else_) expr(e->parts->else_, bu);
        st_ = join(then, st_);
        finish_hidden(e, hidden);
        end_scope();
    }

    void finish_hidden(Expr* e, Local* hidden) {
        if (!hidden) return;
        std::uint8_t x = get(hidden);
        e->drop_hidden = !st_.dead && x != moved;
        if (x == maybe) hidden->clear_on_move = true;
    }

    void match_expr(Expr* e, Use u) {
        Use bu = branch_use(e, u);
        Expr* v = e->parts->scrutinee;
        Local* root = place_root(v);
        // `match mut place` (CLX-233): the names are `mut` views of its parts, so no arm takes it apart.
        bool by_mut = e->by_mut && root;
        if (scan_) {
            bool any = false;
            for (MatchArm& a : e->parts->arms) {
                scopes_.emplace_back();
                bind(a.pattern, false, nullptr, "");
                if (a.guard) condition(a.guard);
                expr(a.body, bu);
                end_scope();
                a.consumes = !by_mut && binds_moved(a.pattern);
                any = any || a.consumes;
            }
            if (any && root && is_local_name(v)) {
                moved_any_.insert(root);
                kept_whole_.insert(root);  // its names take its value as it is (CLX-310)
            }
            expr(v, by_mut ? Use::change : root ? Use::view : Use::consume);
            return;
        }
        scopes_.emplace_back();
        Local* hidden = nullptr;
        if (by_mut) {
            expr(v, Use::change);
        } else if (root) {
            expr(v, Use::view);
        } else {
            expr(v, Use::consume);
            if (!copyable(v->type)) {
                if (!e->parts->hidden) e->add(ctx_.arena).hidden = make_hidden(v);
                hidden = e->parts->hidden;
                declare(hidden);
            }
        }
        bool whole = root && is_local_name(v) && owns_local(root);
        State start = st_;
        State out = dead_state();
        for (MatchArm& a : e->parts->arms) {
            st_ = start;
            a.consumes = a.consumes && (whole || hidden);
            Local* taken = !a.consumes ? nullptr : whole ? root : hidden;
            if (taken) take(taken, v);
            if (a.guard) {
                // The names only look at the value until the guard is true, since the arms after this
                // one look at it when it isn't. What the guard moved or changed stays so for them.
                scopes_.emplace_back();
                bind(a.pattern, false, taken ? nullptr : root, place_text(v), by_mut ? ViewOf::mut_part : ViewOf::part, v);
                bool looks = root && !copyable(v->type);
                if (looks) {
                    borrows_.push_back({root, nullptr, v->span, v, field_path(v)});
                    borrows_.back().looked = borrows_.back().guard = true;
                }
                condition(a.guard);
                if (looks) borrows_.pop_back();
                unborrow_scope();
                end_scope();
                State then = st_;
                if (taken) set(taken, live);
                start = join(start, st_);
                st_ = then;
            }
            scopes_.emplace_back();
            bind(a.pattern, a.consumes, a.consumes || !root ? nullptr : root, place_text(v),
                 by_mut ? ViewOf::mut_part : ViewOf::part, v);
            expr(a.body, bu);
            a.drops = drops_from(scopes_.size() - 1);
            unborrow_scope();
            end_scope();
            out = join(out, st_);
        }
        st_ = out;
        finish_hidden(e, hidden);
        end_scope();
    }

    MoveContext ctx_;
    bool report_;
    bool scan_ = false;
    int muted_ = 0;
    bool noted_ = false;
    State st_;
    std::unordered_map<const Local*, std::uint32_t> ids_;
    std::vector<Local*> locals_;
    std::vector<Span> moved_at_;
    std::vector<bool> reported_;
    std::vector<std::vector<Local*>> scopes_;
    std::vector<Loop> loops_;
    std::vector<Borrow> borrows_;
    std::vector<std::size_t> borrow_scopes_;  // for each borrow made by a name, its scope's depth
    std::unordered_set<const Local*> moved_any_;
    std::unordered_set<const Local*> captured_;
    std::unordered_map<const Local*, ViewOf> view_of_;
    std::unordered_map<const Local*, std::string> part_of_;
    std::unordered_map<const Local*, std::string> found_;  // views of a value `m.find(k)` found: the map
    // CLX-293: the locals the scan saw moved, changed or assigned to, wholly or in part; the views
    // of text the walk has made, which a change of `root` makes copies again: those the names in
    // scope keep, down to the scope `depth`, and those the statements being walked keep in
    // temporaries; and the locals changed since the outermost of those statements started.
    std::unordered_set<const Local*> touched_;
    // From the scan: how many elements a list's indexes by literals reach, and the lists used in
    // any other way, which `split_first` needs whole (CLX-309).
    std::unordered_map<const Local*, std::uint32_t> indexed_;
    std::unordered_set<const Local*> whole_;
    // From the scan: the lists and `String`s each loop's passes start empty, and the loops around
    // what's being scanned.
    Item* self_ = nullptr;
    std::unordered_map<const void*, std::vector<Local*>> starts_;
    std::unordered_set<const void*> turns_;  // the loops that `return` a call of the function itself
    std::vector<const void*> loop_scan_;
    std::vector<Kept>* kept_ = nullptr;
    // From the scan: the values each `var` String is given, and the locals changed in place, read
    // by a closure or taken apart; then the vars that may hold a view (CLX-310).
    std::unordered_map<const Local*, std::vector<Expr*>> var_values_;
    std::unordered_set<const Local*> kept_whole_;
    std::unordered_set<const Local*> var_views_;
    struct LiveView {
        Expr* parts;
        Local* root;
        std::size_t depth;
    };
    std::vector<LiveView> scope_views_;
    std::vector<LiveView> temp_views_;
    std::vector<const Local*> stmt_changes_;
    int stmt_depth_ = 0;
};

}  // namespace

// Goes over the functions with something in `kept` that something can tell the memory of again, so
// that each pass of its loop starts with none.
void give_up_kept(MoveContext ctx, const std::vector<Kept>& kept, const Sources& sources) {
    if (kept.empty() || ctx.diags.error_count() != 0) return;
    Rooms rooms(ctx.names, sources);
    std::vector<Item*> again;
    std::unordered_set<const Item*> listed;
    for (const Kept& k : kept) {
        if (k.local->shows_room || !rooms.asked(k.fn, k.local)) continue;
        k.local->shows_room = true;
        k.local->kept_in = nullptr;
        if (listed.insert(k.fn).second) again.push_back(k.fn);
    }
    std::vector<Kept> same;
    for (Item* f : again) Pass(ctx, false, &same).run(f);
}

void check_moves(MoveContext ctx, Item* fn, bool report) {
    if (fn->body) Pass(ctx, report, nullptr).run(fn);
}

void check_moves_all(MoveContext ctx, const std::vector<std::pair<Item*, bool>>& fns, const Sources& sources) {
    if (fns.empty()) return;
    unsigned nthreads = fns.size() >= 64 ? std::min<unsigned>(static_cast<unsigned>(fns.size() / 16), job_count()) : 1;
    if (nthreads <= 1) {
        std::vector<Kept> kept;
        for (auto [fn, report] : fns) {
            if (fn->body) Pass(ctx, report, &kept).run(fn);
        }
        give_up_kept(ctx, kept, sources);
        return;
    }
    struct WorkerOut {
        Arena arena;
        std::vector<Kept> kept;
        std::vector<std::pair<std::size_t, std::unique_ptr<Diagnostics>>> diags;
    };
    std::vector<std::unique_ptr<WorkerOut>> outs(nthreads);
    for (unsigned t = 0; t < nthreads; t++) outs[t] = std::make_unique<WorkerOut>();
    std::atomic<std::size_t> next{0};
    std::vector<std::thread> workers;
    workers.reserve(nthreads);
    for (unsigned t = 0; t < nthreads; t++) {
        workers.emplace_back([&, t] {
            WorkerOut& wo = *outs[t];
            for (;;) {
                std::size_t i = next.fetch_add(1, std::memory_order_relaxed);
                if (i >= fns.size()) break;
                Item* fn = fns[i].first;
                if (!fn->body) continue;
                auto local_diags = std::make_unique<Diagnostics>(sources);
                Pass({ctx.names, wo.arena, *local_diags}, fns[i].second, &wo.kept).run(fn);
                if (!local_diags->all().empty()) wo.diags.emplace_back(i, std::move(local_diags));
            }
        });
    }
    for (auto& w : workers) w.join();
    std::vector<std::pair<std::size_t, std::unique_ptr<Diagnostics>>> all_diags;
    for (auto& wo : outs) {
        ctx.arena.adopt(std::move(wo->arena));
        for (auto& entry : wo->diags) all_diags.push_back(std::move(entry));
    }
    if (!all_diags.empty()) {
        std::sort(all_diags.begin(), all_diags.end(), [](const auto& a, const auto& b) { return a.first < b.first; });
        for (auto& [idx, d] : all_diags) ctx.diags.adopt(std::move(*d));
    }
    std::vector<Kept> kept;
    for (auto& wo : outs) kept.insert(kept.end(), wo->kept.begin(), wo->kept.end());
    give_up_kept(ctx, kept, sources);
}

}  // namespace calx
