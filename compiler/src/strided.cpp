#include "strided.h"

#include <algorithm>
#include <unordered_map>
#include <unordered_set>

#include "types.h"

namespace calx {
namespace {

// No factor or offset of a program's is near this, and sums of a few of them can't overflow.
constexpr std::uint64_t kMost = std::uint64_t{1} << 32;
constexpr std::size_t kMostTerms = 4;
constexpr std::size_t kMostNodes = 400;

class Finder {
public:
    explicit Finder(const Stmt* loop) : count_(loop->local) {}

    std::vector<StridedIndex> find(const Stmt* loop) {
        collect(loop->body);
        if (!block(loop->body)) return {};
        bool any = false;
        for (const StridedIndex& u : found_) any = any || (u.per > 0 && (u.per > 1 || u.plus > 0 || !u.terms.empty()));
        return any ? std::move(found_) : std::vector<StridedIndex>{};
    }

private:
    const Local* count_;
    std::size_t nodes_ = 0;
    std::unordered_set<const Local*> inside_;    // the body's own
    std::unordered_set<const Local*> assigned_;  // that it gives a value, whole or in part
    std::unordered_map<const Local*, StridedIndex> lets_;
    std::vector<StridedIndex> found_;

    static bool is_name(const Expr* e) {
        return (e->kind == ExprKind::self || (e->kind == ExprKind::name && e->ref == Ref::local)) && e->local;
    }

    // A number, or another value with no memory of its own or address in it. What names a type, as
    // `Kind` in `Kind.Air`, has none.
    static bool is_plain(const Type* t) {
        if (!t) return false;
        switch (t->kind) {
            case TypeKind::bool_: case TypeKind::int_: case TypeKind::char_: case TypeKind::rune: case TypeKind::float_:
            case TypeKind::simd:
                return true;
            case TypeKind::struct_: case TypeKind::array: case TypeKind::tuple: case TypeKind::enum_: return is_copy(t) && !t->has_pointer;
            default: return false;
        }
    }

    static bool is_list(const Type* t) { return t && t->kind == TypeKind::list && !t->heap && !t->boxed && !t->shared && !t->arena_list; }

    // --- what the body names and changes ---

    void collect(const Block* b) {
        if (!b) return;
        for (const Stmt* s : b->stmts) {
            if (s->kind == StmtKind::let && s->local) inside_.insert(s->local);
            if (s->kind == StmtKind::assign) {
                // An element of a list is somewhere else than what holds the list.
                const Expr* t = s->target;
                while ((t->kind == ExprKind::field || t->kind == ExprKind::index) && !(t->kind == ExprKind::index && is_list(t->lhs->type))) t = t->lhs;
                if (is_name(t)) assigned_.insert(t->local);
                collect(s->target);
            }
            collect(s->value);
        }
        collect(b->tail);
    }

    void collect(const Expr* e) {
        if (!e) return;
        if (e->kind == ExprKind::if_) {
            collect(e->cond);
            collect(e->parts->else_);
        }
        if (e->kind == ExprKind::if_ || e->kind == ExprKind::block) collect(e->block);
        else if (e->kind == ExprKind::binary || e->kind == ExprKind::unary || e->kind == ExprKind::field || e->kind == ExprKind::index) {
            collect(e->lhs);
            if (e->kind != ExprKind::unary) collect(e->rhs);
        } else if (e->kind == ExprKind::call) {
            collect(e->callee);
            for (const Arg& a : e->args) collect(a.value);
        }
    }

    // --- whether it's plain arithmetic ---

    bool block(const Block* b) {
        if (!b) return true;
        for (const Stmt* s : b->stmts) {
            if (s->drop_old || s->drop_value || s->else_ || s->else_block || s->by_mut) return false;
            switch (s->kind) {
                case StmtKind::let:
                    if (!s->local || !is_plain(s->local->type) || !expr(s->value)) return false;
                    if (StridedIndex at; !s->local->is_var && s->local->type->is_usize && linear(s->value, at)) lets_.emplace(s->local, at);
                    break;
                case StmtKind::expr:
                    if (!expr(s->value)) return false;
                    break;
                case StmtKind::assign:
                    if (!is_plain(s->target->type) || !expr(s->target) || !expr(s->value)) return false;
                    break;
                default: return false;
            }
        }
        return expr(b->tail);
    }

    bool expr(const Expr* e) {
        if (!e) return true;
        if (++nodes_ > kMostNodes || e->temp || e->parts->to_dyn) return false;
        if (e->has_bits || (e->ref == Ref::variant && (e->kind == ExprKind::name || e->kind == ExprKind::field))) return true;
        switch (e->kind) {
            case ExprKind::int_lit: case ExprKind::float_lit: case ExprKind::char_lit: case ExprKind::bool_lit: return true;
            case ExprKind::name: case ExprKind::self: return is_plain(e->type) && (is_name(e) || e->ref == Ref::const_);
            case ExprKind::unary: return expr(e->lhs);
            case ExprKind::field: return holder(e->lhs) || expr(e->lhs);
            case ExprKind::index: return index(e);
            case ExprKind::binary: return expr(e->lhs) && expr(e->rhs);
            case ExprKind::if_: return !e->parts->let_pattern && expr(e->cond) && block(e->block) && expr(e->parts->else_);
            case ExprKind::block: return block(e->block);
            case ExprKind::call:
                if (is_length(e)) return true;
                if (e->call == CallKind::prim_method) {
                    if (!e->callee || e->callee->kind != ExprKind::field || !is_plain(e->type) || !expr(e->callee->lhs)) return false;
                } else if (e->call != CallKind::convert) {
                    return false;
                }
                for (const Arg& a : e->args) {
                    if (!expr(a.value)) return false;
                }
                return !e->parts->trailing;
            default: return false;
        }
    }

    // A variable from outside the loop, or a field of one, held in it and not behind an address.
    bool holder(const Expr* e) const {
        while (e->kind == ExprKind::field) {
            if (e->temp || !e->lhs || !e->lhs->type || e->lhs->type->kind != TypeKind::struct_ || e->is_tuple_index) return false;
            e = e->lhs;
        }
        return is_name(e) && !e->temp && !e->moves && e->local != count_ && !inside_.count(e->local);
    }

    const Local* holder_of(const Expr* e) const {
        while (e->kind == ExprKind::field) e = e->lhs;
        return e->local;
    }

    // `xs.len()`, of a list the loop doesn't change the length of.
    bool is_length(const Expr* e) const {
        return e->kind == ExprKind::call && e->call == CallKind::builtin_method && e->bmethod == BMethod::len && e->callee &&
               e->callee->kind == ExprKind::field && is_list(e->callee->lhs->type) && holder(e->callee->lhs);
    }

    bool index(const Expr* e) {
        const Type* at = e->lhs->type;
        if (!at || e->box_value || e->map_find || !is_plain(e->type)) return false;
        bool list = is_list(at);
        if (list ? !holder(e->lhs) : at->kind != TypeKind::array || !(holder(e->lhs) || expr(e->lhs))) return false;
        if (!expr(e->rhs)) return false;
        if (!list && e->rhs->has_bits && e->rhs->const_bits < at->length) return true;  // checked when compiling
        StridedIndex u;
        if (!linear(e->rhs, u)) return false;
        u.index = e;
        found_.push_back(std::move(u));
        return true;
    }

    // --- how an index grows ---

    // Whether `e` is the same on every turn, and has nothing in it that can stop the program. Its
    // arithmetic goes round as it does in the loop.
    bool is_steady(const Expr* e) const {
        if (e->has_bits) return true;
        if (is_length(e)) return true;
        if (e->kind == ExprKind::binary) {
            return (e->op == Op::add || e->op == Op::sub || e->op == Op::mul) && is_steady(e->lhs) && is_steady(e->rhs);
        }
        return e->type && e->type->is_usize && (e->kind == ExprKind::field || is_name(e)) && holder(e) && !assigned_.count(holder_of(e));
    }

    bool linear(Expr* e, StridedIndex& out) const {
        if (!e->type || !e->type->is_usize) return false;
        if (e->has_bits) {
            out.plus = e->const_bits;
            return out.plus < kMost;
        }
        if (is_name(e)) {
            if (e->local == count_) {
                out.per = 1;
                return true;
            }
            if (auto it = lets_.find(e->local); it != lets_.end()) {
                out = it->second;
                return true;
            }
        }
        if (is_steady(e)) {
            out.terms.push_back({e, 1});
            return true;
        }
        if (e->kind != ExprKind::binary) return false;
        StridedIndex a, b;
        if ((e->op != Op::add && e->op != Op::mul) || !linear(e->lhs, a) || !linear(e->rhs, b)) return false;
        if (e->op == Op::add) {
            out = std::move(a);
            out.per += b.per;
            out.plus += b.plus;
            out.terms.insert(out.terms.end(), b.terms.begin(), b.terms.end());
            return out.per < kMost && out.plus < kMost && out.terms.size() <= kMostTerms;
        }
        // By a constant, on either side.
        if (a.per == 0 && a.terms.empty()) std::swap(a, b);
        if (b.per != 0 || !b.terms.empty()) return false;
        // The loop guard divides by each term's factor. A zero product needs no terms at all.
        if (b.plus == 0) {
            out = {};
            return true;
        }
        out = std::move(a);
        bool fits = times(out.per, b.plus) && times(out.plus, b.plus);
        for (StridedIndex::Term& t : out.terms) fits = fits && times(t.times, b.plus);
        return fits;
    }

    static bool times(std::uint64_t& n, std::uint64_t by) {
        if (n >= kMost || by >= kMost) return false;
        n *= by;
        return n < kMost;
    }
};

}  // namespace

std::vector<StridedIndex> strided_indexes(const Stmt* s) {
    const Expr* it = s->value;
    if (!s->local || s->local->is_var || !s->local->type->is_usize || s->rev || s->step || s->enumerate || s->iter_mut || s->zip_with ||
        !it || it->kind != ExprKind::range || it->inclusive || !it->lhs || !it->rhs) {
        return {};
    }
    return Finder(s).find(s);
}

}  // namespace calx
