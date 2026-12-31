#include "eval_fast.h"

#include <algorithm>
#include <bit>
#include <charconv>
#include <cmath>
#include <cstdint>
#include <cstdio>
#include <cstring>
#include <limits>
#include <string>
#include <unordered_map>
#include <vector>

namespace calx {

namespace {

constexpr std::uint64_t kStepLimit = 2'000'000;
constexpr int kMaxDepth = 128;

struct Val {
    enum class Kind : std::uint8_t { unit, bool_, int_, float_, char_, rune, str, list, tuple, opt };
    Kind kind = Kind::unit;
    const Type* type = nullptr;
    std::uint64_t bits = 0;  // bool (0/1), signed/unsigned int (sign-extended if signed), char, rune
    double f = 0.0;
    std::string s;
    std::vector<Val> elems;  // list, tuple, opt (size 0 = none, size 1 = some)
};

std::uint64_t mask_int(std::uint64_t v, const Type* t) {
    if (!t || t->kind != TypeKind::int_) return v;
    int bits = t->is_usize ? 64 : static_cast<int>(t->bits);
    if (bits >= 64) return v;
    std::uint64_t m = (std::uint64_t{1} << bits) - 1;
    v &= m;
    if (t->is_signed && (v & (std::uint64_t{1} << (bits - 1)))) {
        v |= ~m;
    }
    return v;
}

std::int64_t as_i64(const Val& v) { return static_cast<std::int64_t>(v.bits); }

std::uint64_t as_u64(const Val& v) {
    if (v.type && v.type->kind == TypeKind::int_ && !v.type->is_usize && v.type->bits < 64) {
        return v.bits & ((std::uint64_t{1} << v.type->bits) - 1);
    }
    return v.bits;
}

Val make_int(std::uint64_t bits, const Type* t) {
    Val v;
    v.kind = Val::Kind::int_;
    v.type = t;
    v.bits = mask_int(bits, t);
    return v;
}

Val make_float(double d, const Type* t) {
    Val v;
    v.kind = Val::Kind::float_;
    v.type = t;
    v.f = (t && t->bits == 32) ? static_cast<double>(static_cast<float>(d)) : d;
    return v;
}

Val make_bool(bool b, const Type* t) {
    Val v;
    v.kind = Val::Kind::bool_;
    v.type = t;
    v.bits = b ? 1 : 0;
    return v;
}

Val make_str(std::string s, const Type* t) {
    Val v;
    v.kind = Val::Kind::str;
    v.type = t;
    v.s = std::move(s);
    return v;
}

bool append_utf8(std::string& out, std::uint32_t cp) {
    if (cp > 0x10FFFF || (cp >= 0xD800 && cp <= 0xDFFF)) return false;
    if (cp < 0x80) {
        out.push_back(static_cast<char>(cp));
    } else if (cp < 0x800) {
        out.push_back(static_cast<char>(0xC0 | (cp >> 6)));
        out.push_back(static_cast<char>(0x80 | (cp & 0x3F)));
    } else if (cp < 0x10000) {
        out.push_back(static_cast<char>(0xE0 | (cp >> 12)));
        out.push_back(static_cast<char>(0x80 | ((cp >> 6) & 0x3F)));
        out.push_back(static_cast<char>(0x80 | (cp & 0x3F)));
    } else {
        out.push_back(static_cast<char>(0xF0 | (cp >> 18)));
        out.push_back(static_cast<char>(0x80 | ((cp >> 12) & 0x3F)));
        out.push_back(static_cast<char>(0x80 | ((cp >> 6) & 0x3F)));
        out.push_back(static_cast<char>(0x80 | (cp & 0x3F)));
    }
    return true;
}

bool format_float_exact(double d, bool is_f32, std::string& out) {
#if defined(__ENVIRONMENT_MAC_OS_X_VERSION_MIN_REQUIRED__) && __ENVIRONMENT_MAC_OS_X_VERSION_MIN_REQUIRED__ < 130300
    // macOS has std::to_chars for floats since 13.3, and the released compiler runs on 11, so the
    // program formats the number as it runs (CLX-957).
    (void)d, (void)is_f32, (void)out;
    return false;
#else
    if (std::isnan(d) || std::isinf(d)) return false;  // let native runtime handle NaN/Infinity formatting
    // Avoid scientific notation edge cases where Calx's Java-style float printer differs from std::to_chars.
    double ad = std::fabs(d);
    if (ad != 0.0 && (ad < 1e-3 || ad >= 1e7)) return false;
    char buf[64];
    std::to_chars_result res = is_f32 ? std::to_chars(buf, buf + sizeof buf, static_cast<float>(d))
                                      : std::to_chars(buf, buf + sizeof buf, d);
    if (res.ec != std::errc{}) return false;
    std::string_view sv(buf, static_cast<std::size_t>(res.ptr - buf));
    if (sv.find('e') != std::string_view::npos || sv.find('E') != std::string_view::npos) return false;
    out.append(sv);
    if (sv.find('.') == std::string_view::npos) out.append(".0");
    return true;
#endif
}

bool format_val(const Val& v, std::string& out, bool quoted_str = false) {
    switch (v.kind) {
        case Val::Kind::unit:
            out += "()";
            return true;
        case Val::Kind::bool_:
            out += (v.bits ? "true" : "false");
            return true;
        case Val::Kind::int_: {
            char buf[32];
            if (v.type && v.type->is_signed) {
                auto res = std::to_chars(buf, buf + sizeof buf, as_i64(v));
                out.append(buf, static_cast<std::size_t>(res.ptr - buf));
            } else {
                auto res = std::to_chars(buf, buf + sizeof buf, as_u64(v));
                out.append(buf, static_cast<std::size_t>(res.ptr - buf));
            }
            return true;
        }
        case Val::Kind::float_:
            return format_float_exact(v.f, v.type && v.type->bits == 32, out);
        case Val::Kind::char_:
        case Val::Kind::rune:
            return append_utf8(out, static_cast<std::uint32_t>(v.bits));
        case Val::Kind::str:
            if (quoted_str) {
                out.push_back('"');
                for (unsigned char c : v.s) {
                    if (c == '"' || c == '\\') { out.push_back('\\'); out.push_back(static_cast<char>(c)); }
                    else if (c == '\n') out += "\\n";
                    else if (c == '\r') out += "\\r";
                    else if (c == '\t') out += "\\t";
                    else if (c < 0x20 || c >= 0x7F) return false;
                    else out.push_back(static_cast<char>(c));
                }
                out.push_back('"');
            } else {
                out.append(v.s);
            }
            return true;
        case Val::Kind::list:
            out.push_back('[');
            for (std::size_t i = 0; i < v.elems.size(); i++) {
                if (i) out += ", ";
                if (!format_val(v.elems[i], out, true)) return false;
            }
            out.push_back(']');
            return true;
        case Val::Kind::tuple:
            out.push_back('(');
            for (std::size_t i = 0; i < v.elems.size(); i++) {
                if (i) out += ", ";
                if (!format_val(v.elems[i], out, true)) return false;
            }
            out.push_back(')');
            return true;
        case Val::Kind::opt:
            if (v.elems.empty()) {
                out += "none";
                return true;
            }
            out += "some(";
            if (!format_val(v.elems[0], out, true)) return false;
            out.push_back(')');
            return true;
    }
    return false;
}

bool val_eq(const Val& a, const Val& b) {
    if (a.kind != b.kind) return false;
    switch (a.kind) {
        case Val::Kind::unit: return true;
        case Val::Kind::bool_:
        case Val::Kind::int_:
        case Val::Kind::char_:
        case Val::Kind::rune: return a.bits == b.bits;
        case Val::Kind::float_: return a.f == b.f;
        case Val::Kind::str: return a.s == b.s;
        case Val::Kind::list:
        case Val::Kind::tuple:
        case Val::Kind::opt:
            if (a.elems.size() != b.elems.size()) return false;
            for (std::size_t i = 0; i < a.elems.size(); i++) {
                if (!val_eq(a.elems[i], b.elems[i])) return false;
            }
            return true;
    }
    return false;
}

enum class Flow { normal, return_, break_, continue_, bail };

class FastEval {
public:
    FastEval(const Program& prog, const Names& names) : prog_(prog), names_(names) {}

    bool run(int& out_status) {
        if (!prog_.main || prog_.main->is_extern || !prog_.main->body) return false;
        // Only run when program has no @on_load hooks or FFI exports.
        if (!prog_.exports.empty() || !prog_.c_exports.empty()) return false;
        for (const Module* m : prog_.modules) {
            if (!m || m->builtin) continue;
            for (const Item* it : m->items) {
                for (const Attribute& a : it->attributes) {
                    if (a.name.parts.size() == 1 && names_.text(a.name.parts[0]) == "on_load") return false;
                }
            }
        }
        Val ret;
        Flow fl = call_fn(prog_.main, {}, ret);
        if (fl == Flow::bail || bailed_) return false;
        if (!stdout_buf_.empty()) std::fwrite(stdout_buf_.data(), 1, stdout_buf_.size(), stdout);
        if (!stderr_buf_.empty()) std::fwrite(stderr_buf_.data(), 1, stderr_buf_.size(), stderr);
        out_status = 0;
        return true;
    }

private:
    bool supported_type(const Type* t) const {
        if (!t) return false;
        switch (t->kind) {
            case TypeKind::unit:
            case TypeKind::never:
            case TypeKind::bool_:
            case TypeKind::int_:
            case TypeKind::char_:
            case TypeKind::rune:
            case TypeKind::float_:
            case TypeKind::str:
            case TypeKind::string:
                return true;
            case TypeKind::list:
                return !t->heap && !t->boxed && !t->shared && !t->arena_list && supported_type(t->elem);
            case TypeKind::array:
            case TypeKind::optional:
                return supported_type(t->elem);
            case TypeKind::tuple:
                for (const Type* e : t->elems) if (!supported_type(e)) return false;
                return true;
            default:
                return false;
        }
    }

    bool step() {
        if (++steps_ > kStepLimit) {
            bailed_ = true;
            return false;
        }
        return true;
    }

    struct Env {
        std::unordered_map<const Local*, Val> vars;
    };

    Flow call_fn(const Item* fn, const std::vector<Val>& args, Val& out) {
        if (!fn || !fn->body || fn->is_extern || fn->error || depth_ >= kMaxDepth) {
            bailed_ = true;
            return Flow::bail;
        }
        if (fn->params.size() != args.size()) {
            bailed_ = true;
            return Flow::bail;
        }
        depth_++;
        Env env;
        for (std::size_t i = 0; i < fn->params.size(); i++) {
            if (fn->params[i].mode == ParamMode::mut) {
                bailed_ = true;
                depth_--;
                return Flow::bail;
            }
            if (!fn->params[i].local) {
                bailed_ = true;
                depth_--;
                return Flow::bail;
            }
            env.vars[fn->params[i].local] = args[i];
        }
        Val ret;
        Flow fl = eval_block(fn->body, env, ret);
        depth_--;
        if (fl == Flow::bail || bailed_) return Flow::bail;
        if (fl == Flow::return_) {
            out = std::move(return_val_);
            return Flow::normal;
        }
        out = std::move(ret);
        return Flow::normal;
    }

    Flow eval_block(const Block* b, Env& env, Val& out) {
        if (!b) return Flow::normal;
        for (const Stmt* s : b->stmts) {
            if (!step()) return Flow::bail;
            Flow fl = eval_stmt(s, env);
            if (fl != Flow::normal) return fl;
        }
        if (b->tail) return eval_expr(b->tail, env, out);
        out = Val{};
        return Flow::normal;
    }

    Flow eval_stmt(const Stmt* s, Env& env) {
        if (!s) return Flow::normal;
        switch (s->kind) {
            case StmtKind::let: {
                if (s->else_ || s->else_block || s->by_mut) { bailed_ = true; return Flow::bail; }
                Val v;
                if (eval_expr(s->value, env, v) != Flow::normal) return Flow::bail;
                if (s->local) {
                    env.vars[s->local] = std::move(v);
                    return Flow::normal;
                }
                if (s->pattern && s->pattern->kind == PatternKind::wildcard) return Flow::normal;
                if (s->pattern && s->pattern->kind == PatternKind::tuple && v.kind == Val::Kind::tuple &&
                    s->pattern->elems.size() == v.elems.size()) {
                    for (std::size_t i = 0; i < v.elems.size(); i++) {
                        const Pattern* p = s->pattern->elems[i];
                        if (p->kind == PatternKind::binding && p->local) env.vars[p->local] = std::move(v.elems[i]);
                        else if (p->kind != PatternKind::wildcard) { bailed_ = true; return Flow::bail; }
                    }
                    return Flow::normal;
                }
                bailed_ = true;
                return Flow::bail;
            }
            case StmtKind::assign: {
                Val rhs;
                if (eval_expr(s->value, env, rhs) != Flow::normal) return Flow::bail;
                Val* slot = eval_place(s->target, env);
                if (!slot) { bailed_ = true; return Flow::bail; }
                if (!s->compound) {
                    *slot = std::move(rhs);
                    return Flow::normal;
                }
                Val res;
                if (!eval_binop(s->op, *slot, rhs, s->target->type, res)) { bailed_ = true; return Flow::bail; }
                *slot = std::move(res);
                return Flow::normal;
            }
            case StmtKind::expr: {
                Val ignored;
                return eval_expr(s->value, env, ignored);
            }
            case StmtKind::return_: {
                Val v;
                if (s->value && eval_expr(s->value, env, v) != Flow::normal) return Flow::bail;
                return_val_ = std::move(v);
                return Flow::return_;
            }
            case StmtKind::break_: {
                Val v;
                if (s->value && eval_expr(s->value, env, v) != Flow::normal) return Flow::bail;
                break_val_ = std::move(v);
                return Flow::break_;
            }
            case StmtKind::continue_:
                return Flow::continue_;
            case StmtKind::while_: {
                for (;;) {
                    if (!step()) return Flow::bail;
                    Val c;
                    if (eval_expr(s->cond, env, c) != Flow::normal) return Flow::bail;
                    if (!c.bits) break;
                    Val ignored;
                    Flow fl = eval_block(s->body, env, ignored);
                    if (fl == Flow::break_) break;
                    if (fl == Flow::continue_ || fl == Flow::normal) continue;
                    return fl;
                }
                return Flow::normal;
            }
            case StmtKind::for_: {
                if (s->is_parallel || s->iter_mut || s->rev || s->enumerate || s->text_iter != BMethod::none ||
                    s->map_values || s->range_of || s->zip_with || s->step || s->iter_next || !s->local) {
                    bailed_ = true;
                    return Flow::bail;
                }
                if (s->value && s->value->kind == ExprKind::range && s->value->lhs && s->value->rhs) {
                    Val lo, hi;
                    if (eval_expr(s->value->lhs, env, lo) != Flow::normal ||
                        eval_expr(s->value->rhs, env, hi) != Flow::normal) return Flow::bail;
                    const Type* it = s->local->type;
                    if (!it || it->kind != TypeKind::int_) { bailed_ = true; return Flow::bail; }
                    if (it->is_signed) {
                        std::int64_t a = as_i64(lo), b = as_i64(hi);
                        for (std::int64_t i = a; s->value->inclusive ? (i <= b) : (i < b); ) {
                            if (!step()) return Flow::bail;
                            env.vars[s->local] = make_int(static_cast<std::uint64_t>(i), it);
                            Val ignored;
                            Flow fl = eval_block(s->body, env, ignored);
                            if (fl == Flow::break_) break;
                            if (fl == Flow::return_ || fl == Flow::bail) return fl;
                            if (i == b) break;
                            i++;
                        }
                    } else {
                        std::uint64_t a = as_u64(lo), b = as_u64(hi);
                        for (std::uint64_t i = a; s->value->inclusive ? (i <= b) : (i < b); ) {
                            if (!step()) return Flow::bail;
                            env.vars[s->local] = make_int(i, it);
                            Val ignored;
                            Flow fl = eval_block(s->body, env, ignored);
                            if (fl == Flow::break_) break;
                            if (fl == Flow::return_ || fl == Flow::bail) return fl;
                            if (i == b) break;
                            i++;
                        }
                    }
                    return Flow::normal;
                }
                // Iterating over a List or Array
                Val seq;
                if (eval_expr(s->value, env, seq) != Flow::normal) return Flow::bail;
                if (seq.kind != Val::Kind::list) { bailed_ = true; return Flow::bail; }
                for (const Val& elem : seq.elems) {
                    if (!step()) return Flow::bail;
                    env.vars[s->local] = elem;
                    Val ignored;
                    Flow fl = eval_block(s->body, env, ignored);
                    if (fl == Flow::break_) break;
                    if (fl == Flow::return_ || fl == Flow::bail) return fl;
                }
                return Flow::normal;
            }
            case StmtKind::item:
                return Flow::normal;
            default:
                bailed_ = true;
                return Flow::bail;
        }
    }

    Val* eval_place(const Expr* e, Env& env) {
        if (!e) return nullptr;
        if (e->kind == ExprKind::name && e->ref == Ref::local && e->local) {
            auto it = env.vars.find(e->local);
            return it == env.vars.end() ? nullptr : &it->second;
        }
        if (e->kind == ExprKind::index && !e->box_value && !e->map_find) {
            Val* base = eval_place(e->lhs, env);
            if (!base || base->kind != Val::Kind::list) return nullptr;
            Val idx;
            if (eval_expr(e->rhs, env, idx) != Flow::normal) return nullptr;
            std::uint64_t i = as_u64(idx);
            if (i >= base->elems.size()) return nullptr;
            return &base->elems[static_cast<std::size_t>(i)];
        }
        return nullptr;
    }

    bool eval_binop(Op op, const Val& a, const Val& b, const Type* t, Val& out) {
        if (!t) return false;
        if (op == Op::eq) { out = make_bool(val_eq(a, b), nullptr); return true; }
        if (op == Op::ne) { out = make_bool(!val_eq(a, b), nullptr); return true; }
        if (t->kind == TypeKind::float_) {
            double x = a.f, y = b.f;
            switch (op) {
                case Op::add: out = make_float(x + y, t); return true;
                case Op::sub: out = make_float(x - y, t); return true;
                case Op::mul: out = make_float(x * y, t); return true;
                case Op::div: out = make_float(x / y, t); return true;
                case Op::rem: out = make_float(t->bits == 32 ? static_cast<double>(std::fmod(static_cast<float>(x), static_cast<float>(y))) : std::fmod(x, y), t); return true;
                case Op::lt: out = make_bool(x < y, nullptr); return true;
                case Op::le: out = make_bool(x <= y, nullptr); return true;
                case Op::gt: out = make_bool(x > y, nullptr); return true;
                case Op::ge: out = make_bool(x >= y, nullptr); return true;
                default: return false;
            }
        }
        if (t->kind == TypeKind::int_ || t->kind == TypeKind::char_ || t->kind == TypeKind::rune) {
            bool is_signed = t->kind == TypeKind::int_ && t->is_signed;
            int bits = (t->kind == TypeKind::int_) ? (t->is_usize ? 64 : static_cast<int>(t->bits))
                       : (t->kind == TypeKind::char_ ? 16 : 32);
            std::uint64_t ua = as_u64(a), ub = as_u64(b);
            std::int64_t sa = as_i64(a), sb = as_i64(b);
            switch (op) {
                case Op::add: out = make_int(ua + ub, t); return true;
                case Op::sub: out = make_int(ua - ub, t); return true;
                case Op::mul: out = make_int(ua * ub, t); return true;
                case Op::div: {
                    if (ub == 0) return false;  // bail for native divide-by-zero panic
                    if (is_signed) {
                        std::int64_t min_v = bits == 64 ? std::numeric_limits<std::int64_t>::min() : -(std::int64_t{1} << (bits - 1));
                        if (sa == min_v && sb == -1) { out = make_int(static_cast<std::uint64_t>(min_v), t); return true; }
                        out = make_int(static_cast<std::uint64_t>(sa / sb), t);
                    } else {
                        out = make_int(ua / ub, t);
                    }
                    return true;
                }
                case Op::rem: {
                    if (ub == 0) return false;
                    if (is_signed) {
                        std::int64_t min_v = bits == 64 ? std::numeric_limits<std::int64_t>::min() : -(std::int64_t{1} << (bits - 1));
                        if (sa == min_v && sb == -1) { out = make_int(0, t); return true; }
                        out = make_int(static_cast<std::uint64_t>(sa % sb), t);
                    } else {
                        out = make_int(ua % ub, t);
                    }
                    return true;
                }
                case Op::bit_and: out = make_int(ua & ub, t); return true;
                case Op::bit_or: out = make_int(ua | ub, t); return true;
                case Op::bit_xor: out = make_int(ua ^ ub, t); return true;
                case Op::shl: {
                    unsigned mask = (bits == 64) ? 63u : 31u;
                    unsigned sh = static_cast<unsigned>(ub) & mask;
                    out = make_int(ua << sh, t);
                    return true;
                }
                case Op::shr: {
                    unsigned mask = (bits == 64) ? 63u : 31u;
                    unsigned sh = static_cast<unsigned>(ub) & mask;
                    if (is_signed) out = make_int(static_cast<std::uint64_t>(sa >> sh), t);
                    else out = make_int(ua >> sh, t);
                    return true;
                }
                case Op::ushr: {
                    unsigned mask = (bits == 64) ? 63u : 31u;
                    unsigned sh = static_cast<unsigned>(ub) & mask;
                    out = make_int(ua >> sh, t);
                    return true;
                }
                case Op::lt: out = make_bool(is_signed ? (sa < sb) : (ua < ub), nullptr); return true;
                case Op::le: out = make_bool(is_signed ? (sa <= sb) : (ua <= ub), nullptr); return true;
                case Op::gt: out = make_bool(is_signed ? (sa > sb) : (ua > ub), nullptr); return true;
                case Op::ge: out = make_bool(is_signed ? (sa >= sb) : (ua >= ub), nullptr); return true;
                default: return false;
            }
        }
        if (t->kind == TypeKind::str || t->kind == TypeKind::string) {
            switch (op) {
                case Op::lt: out = make_bool(a.s < b.s, nullptr); return true;
                case Op::le: out = make_bool(a.s <= b.s, nullptr); return true;
                case Op::gt: out = make_bool(a.s > b.s, nullptr); return true;
                case Op::ge: out = make_bool(a.s >= b.s, nullptr); return true;
                default: return false;
            }
        }
        return false;
    }

    Flow eval_expr(const Expr* e, Env& env, Val& out) {
        if (!e || !step()) { bailed_ = true; return Flow::bail; }
        if (e->parts->to_dyn) { bailed_ = true; return Flow::bail; }
        if (!supported_type(e->type)) { bailed_ = true; return Flow::bail; }
        if (e->has_bits) {
            if (e->type->kind == TypeKind::float_) {
                double d = 0.0;
                std::memcpy(&d, &e->const_bits, sizeof d);
                out = make_float(d, e->type);
                return Flow::normal;
            }
            if (e->type->kind == TypeKind::bool_) {
                out = make_bool(e->const_bits != 0, e->type);
                return Flow::normal;
            }
            if (e->type->kind == TypeKind::char_ || e->type->kind == TypeKind::rune) {
                Val v;
                v.kind = e->type->kind == TypeKind::char_ ? Val::Kind::char_ : Val::Kind::rune;
                v.type = e->type;
                v.bits = e->const_bits;
                out = std::move(v);
                return Flow::normal;
            }
            if (e->type->kind == TypeKind::int_) {
                out = make_int(e->const_bits, e->type);
                return Flow::normal;
            }
        }
        switch (e->kind) {
            case ExprKind::int_lit:
                if (e->type->kind == TypeKind::float_) out = make_float(static_cast<double>(static_cast<std::int64_t>(e->const_bits)), e->type);
                else out = make_int(e->has_bits ? e->const_bits : e->literal->int_value, e->type);
                return Flow::normal;
            case ExprKind::float_lit: {
                if (!e->has_bits) { bailed_ = true; return Flow::bail; }
                double d = 0.0;
                std::memcpy(&d, &e->const_bits, sizeof d);
                out = make_float(d, e->type);
                return Flow::normal;
            }
            case ExprKind::bool_lit:
                out = make_bool(e->bool_value, e->type);
                return Flow::normal;
            case ExprKind::char_lit: {
                Val v;
                v.kind = e->type->kind == TypeKind::char_ ? Val::Kind::char_ : Val::Kind::rune;
                v.type = e->type;
                v.bits = e->has_bits ? e->const_bits : e->literal->int_value;
                out = std::move(v);
                return Flow::normal;
            }
            case ExprKind::none_lit: {
                Val v;
                v.kind = Val::Kind::opt;
                v.type = e->type;
                out = std::move(v);
                return Flow::normal;
            }
            case ExprKind::string_lit: {
                std::string s;
                std::size_t interp_i = 0;
                for (const StringPart& part : e->literal->parts) {
                    if (!part.is_expr) {
                        s.append(part.text);
                    } else {
                        if (part.spec.present || interp_i >= e->parts->interpolations.size()) {
                            bailed_ = true;
                            return Flow::bail;
                        }
                        Val iv;
                        if (eval_expr(e->parts->interpolations[interp_i++], env, iv) != Flow::normal) return Flow::bail;
                        if (!format_val(iv, s, false)) { bailed_ = true; return Flow::bail; }
                    }
                }
                out = make_str(std::move(s), e->type);
                return Flow::normal;
            }
            case ExprKind::name:
                if (e->ref == Ref::local && e->local) {
                    auto it = env.vars.find(e->local);
                    if (it == env.vars.end()) { bailed_ = true; return Flow::bail; }
                    out = it->second;
                    return Flow::normal;
                }
                if (e->ref == Ref::const_) {
                    if (e->has_bits) {
                        if (e->type->kind == TypeKind::float_) {
                            double d = 0.0;
                            std::memcpy(&d, &e->const_bits, sizeof d);
                            out = make_float(d, e->type);
                            return Flow::normal;
                        }
                        if (e->type->kind == TypeKind::bool_) {
                            out = make_bool(e->const_bits != 0, e->type);
                            return Flow::normal;
                        }
                        if (e->type->kind == TypeKind::int_) {
                            out = make_int(e->const_bits, e->type);
                            return Flow::normal;
                        }
                    }
                    if (e->item && e->item->value) {
                        auto it = consts_.find(e->item);
                        if (it != consts_.end()) {
                            out = it->second;
                            return Flow::normal;
                        }
                        Env empty_env;
                        Val cv;
                        if (eval_expr(e->item->value, empty_env, cv) != Flow::normal) return Flow::bail;
                        consts_.emplace(e->item, cv);
                        out = std::move(cv);
                        return Flow::normal;
                    }
                    bailed_ = true;
                    return Flow::bail;
                }
                bailed_ = true;
                return Flow::bail;
            case ExprKind::unary: {
                Val x;
                if (eval_expr(e->lhs, env, x) != Flow::normal) return Flow::bail;
                switch (e->op) {
                    case Op::neg:
                        if (e->type->kind == TypeKind::float_) out = make_float(-x.f, e->type);
                        else out = make_int(0ull - as_u64(x), e->type);
                        return Flow::normal;
                    case Op::bit_not:
                        out = make_int(~as_u64(x), e->type);
                        return Flow::normal;
                    case Op::log_not:
                        out = make_bool(!x.bits, e->type);
                        return Flow::normal;
                    default:
                        bailed_ = true;
                        return Flow::bail;
                }
            }
            case ExprKind::binary: {
                if (e->op == Op::log_and) {
                    Val a;
                    if (eval_expr(e->lhs, env, a) != Flow::normal) return Flow::bail;
                    if (!a.bits) { out = make_bool(false, e->type); return Flow::normal; }
                    Val b;
                    if (eval_expr(e->rhs, env, b) != Flow::normal) return Flow::bail;
                    out = make_bool(b.bits != 0, e->type);
                    return Flow::normal;
                }
                if (e->op == Op::log_or) {
                    Val a;
                    if (eval_expr(e->lhs, env, a) != Flow::normal) return Flow::bail;
                    if (a.bits) { out = make_bool(true, e->type); return Flow::normal; }
                    Val b;
                    if (eval_expr(e->rhs, env, b) != Flow::normal) return Flow::bail;
                    out = make_bool(b.bits != 0, e->type);
                    return Flow::normal;
                }
                if (e->op == Op::coalesce) {
                    Val a;
                    if (eval_expr(e->lhs, env, a) != Flow::normal) return Flow::bail;
                    if (a.kind == Val::Kind::opt && !a.elems.empty()) {
                        out = std::move(a.elems[0]);
                        return Flow::normal;
                    }
                    return eval_expr(e->rhs, env, out);
                }
                Val a, b;
                if (eval_expr(e->lhs, env, a) != Flow::normal || eval_expr(e->rhs, env, b) != Flow::normal) return Flow::bail;
                if (!eval_binop(e->op, a, b, e->lhs->type, out)) { bailed_ = true; return Flow::bail; }
                if (e->type->kind == TypeKind::bool_) out.type = e->type;
                return Flow::normal;
            }
            case ExprKind::tuple: {
                Val v;
                v.kind = e->parts->elems.empty() ? Val::Kind::unit : Val::Kind::tuple;
                v.type = e->type;
                v.elems.reserve(e->parts->elems.size());
                for (const Expr* el : e->parts->elems) {
                    Val ev;
                    if (eval_expr(el, env, ev) != Flow::normal) return Flow::bail;
                    v.elems.push_back(std::move(ev));
                }
                out = std::move(v);
                return Flow::normal;
            }
            case ExprKind::array_lit: {
                Val v;
                v.kind = Val::Kind::list;
                v.type = e->type;
                if (e->parts->repeat) {
                    Val val, cnt;
                    if (eval_expr(e->parts->elems[0], env, val) != Flow::normal || eval_expr(e->parts->repeat, env, cnt) != Flow::normal) return Flow::bail;
                    std::uint64_t n = as_u64(cnt);
                    if (n > 100000) { bailed_ = true; return Flow::bail; }
                    v.elems.assign(static_cast<std::size_t>(n), val);
                } else {
                    v.elems.reserve(e->parts->elems.size());
                    for (const Expr* el : e->parts->elems) {
                        Val ev;
                        if (eval_expr(el, env, ev) != Flow::normal) return Flow::bail;
                        v.elems.push_back(std::move(ev));
                    }
                }
                out = std::move(v);
                return Flow::normal;
            }
            case ExprKind::index: {
                if (e->box_value || e->map_find) { bailed_ = true; return Flow::bail; }
                Val base, idx;
                if (eval_expr(e->lhs, env, base) != Flow::normal || eval_expr(e->rhs, env, idx) != Flow::normal) return Flow::bail;
                if (base.kind != Val::Kind::list) { bailed_ = true; return Flow::bail; }
                std::uint64_t i = as_u64(idx);
                if (i >= base.elems.size()) { bailed_ = true; return Flow::bail; }
                out = base.elems[static_cast<std::size_t>(i)];
                return Flow::normal;
            }
            case ExprKind::field: {
                if (!e->is_tuple_index) { bailed_ = true; return Flow::bail; }
                Val base;
                if (eval_expr(e->lhs, env, base) != Flow::normal) return Flow::bail;
                if (base.kind != Val::Kind::tuple || e->field_index >= base.elems.size()) { bailed_ = true; return Flow::bail; }
                out = base.elems[e->field_index];
                return Flow::normal;
            }
            case ExprKind::unwrap: {
                Val v;
                if (eval_expr(e->lhs, env, v) != Flow::normal) return Flow::bail;
                if (v.kind != Val::Kind::opt || v.elems.empty()) { bailed_ = true; return Flow::bail; }
                out = std::move(v.elems[0]);
                return Flow::normal;
            }
            case ExprKind::block:
                return eval_block(e->block, env, out);
            case ExprKind::if_: {
                if (e->parts->let_pattern || e->by_mut) { bailed_ = true; return Flow::bail; }
                Val c;
                if (eval_expr(e->cond, env, c) != Flow::normal) return Flow::bail;
                if (c.bits) return eval_block(e->block, env, out);
                if (e->parts->else_) return eval_expr(e->parts->else_, env, out);
                out = Val{};
                return Flow::normal;
            }
            case ExprKind::loop: {
                for (;;) {
                    if (!step()) return Flow::bail;
                    Val ignored;
                    Flow fl = eval_block(e->block, env, ignored);
                    if (fl == Flow::break_) {
                        out = std::move(break_val_);
                        return Flow::normal;
                    }
                    if (fl == Flow::continue_ || fl == Flow::normal) continue;
                    return fl;
                }
            }
            case ExprKind::match: {
                if (e->by_mut) { bailed_ = true; return Flow::bail; }
                Val scr;
                if (eval_expr(e->parts->scrutinee, env, scr) != Flow::normal) return Flow::bail;
                for (const MatchArm& arm : e->parts->arms) {
                    std::vector<std::pair<const Local*, Val>> binds;
                    bool ok = false;
                    if (!match_pat(arm.pattern, scr, env, binds, ok)) { bailed_ = true; return Flow::bail; }
                    if (!ok) continue;
                    std::vector<std::pair<const Local*, std::pair<bool, Val>>> saved;
                    saved.reserve(binds.size());
                    for (auto& [loc, val] : binds) {
                        auto it = env.vars.find(loc);
                        if (it != env.vars.end()) saved.emplace_back(loc, std::make_pair(true, it->second));
                        else saved.emplace_back(loc, std::make_pair(false, Val{}));
                        env.vars[loc] = std::move(val);
                    }
                    bool guard_ok = true;
                    if (arm.guard) {
                        Val gv;
                        if (eval_expr(arm.guard, env, gv) != Flow::normal) return Flow::bail;
                        guard_ok = (gv.bits != 0);
                    }
                    if (!guard_ok) {
                        for (auto it = saved.rbegin(); it != saved.rend(); ++it) {
                            if (it->second.first) env.vars[it->first] = std::move(it->second.second);
                            else env.vars.erase(it->first);
                        }
                        continue;
                    }
                    Flow fl = eval_expr(arm.body, env, out);
                    for (auto it = saved.rbegin(); it != saved.rend(); ++it) {
                        if (it->second.first) env.vars[it->first] = std::move(it->second.second);
                        else env.vars.erase(it->first);
                    }
                    return fl;
                }
                bailed_ = true;
                return Flow::bail;
            }
            case ExprKind::call:
                return eval_call(e, env, out);
            default:
                bailed_ = true;
                return Flow::bail;
        }
    }

    Flow eval_call(const Expr* e, Env& env, Val& out) {
        switch (e->call) {
            case CallKind::builtin: {
                switch (e->builtin) {
                    case Builtin::print:
                    case Builtin::println:
                    case Builtin::eprint:
                    case Builtin::eprintln: {
                        std::string& dst = (e->builtin == Builtin::eprint || e->builtin == Builtin::eprintln) ? stderr_buf_ : stdout_buf_;
                        if (!e->args.empty()) {
                            Val v;
                            if (eval_expr(e->args[0].value, env, v) != Flow::normal) return Flow::bail;
                            if (!format_val(v, dst, false)) { bailed_ = true; return Flow::bail; }
                        }
                        if (e->builtin == Builtin::println || e->builtin == Builtin::eprintln) dst.push_back('\n');
                        out = Val{};
                        return Flow::normal;
                    }
                    case Builtin::assert_: {
                        Val c;
                        if (eval_expr(e->args[0].value, env, c) != Flow::normal) return Flow::bail;
                        if (!c.bits) { bailed_ = true; return Flow::bail; }  // let native print panic + stack trace
                        out = Val{};
                        return Flow::normal;
                    }
                    default:
                        bailed_ = true;
                        return Flow::bail;
                }
            }
            case CallKind::some: {
                Val v;
                if (eval_expr(e->args[0].value, env, v) != Flow::normal) return Flow::bail;
                Val r;
                r.kind = Val::Kind::opt;
                r.type = e->type;
                r.elems.push_back(std::move(v));
                out = std::move(r);
                return Flow::normal;
            }
            case CallKind::construct: {
                if (e->type->kind == TypeKind::string) {
                    if (e->args.empty()) { out = make_str({}, e->type); return Flow::normal; }
                    if (e->args.size() == 1) {
                        Val a;
                        if (eval_expr(e->args[0].value, env, a) != Flow::normal) return Flow::bail;
                        if (a.kind == Val::Kind::str) { out = make_str(a.s, e->type); return Flow::normal; }
                    }
                }
                if (e->type->kind == TypeKind::list && e->args.empty()) {
                    Val r;
                    r.kind = Val::Kind::list;
                    r.type = e->type;
                    out = std::move(r);
                    return Flow::normal;
                }
                bailed_ = true;
                return Flow::bail;
            }
            case CallKind::convert: {
                if (e->args.size() != 1) { bailed_ = true; return Flow::bail; }
                Val a;
                if (eval_expr(e->args[0].value, env, a) != Flow::normal) return Flow::bail;
                if (e->conv == Conv::exact || e->conv == Conv::wrap || e->conv == Conv::nearest || e->conv == Conv::saturate) {
                    if (e->type->kind == TypeKind::int_ && (a.kind == Val::Kind::int_ || a.kind == Val::Kind::char_ || a.kind == Val::Kind::rune)) {
                        if (e->conv == Conv::saturate) { bailed_ = true; return Flow::bail; }
                        out = make_int(a.bits, e->type);
                        return Flow::normal;
                    }
                    if (e->type->kind == TypeKind::int_ && a.kind == Val::Kind::float_ && e->conv == Conv::saturate) {
                        if (std::isnan(a.f) || std::isinf(a.f)) { bailed_ = true; return Flow::bail; }
                        int bits = e->type->is_usize ? 64 : static_cast<int>(e->type->bits);
                        if (e->type->is_signed) {
                            double lo = bits == 64 ? -9223372036854775808.0 : -static_cast<double>(std::uint64_t{1} << (bits - 1));
                            double hi = bits == 64 ? 9223372036854775808.0 : static_cast<double>(std::uint64_t{1} << (bits - 1));
                            if (a.f < lo || a.f >= hi) { bailed_ = true; return Flow::bail; }
                            out = make_int(static_cast<std::uint64_t>(static_cast<std::int64_t>(a.f)), e->type);
                            return Flow::normal;
                        } else {
                            double hi = bits == 64 ? 18446744073709551616.0 : static_cast<double>(std::uint64_t{1} << bits);
                            if (a.f < 0.0 || a.f >= hi) { bailed_ = true; return Flow::bail; }
                            out = make_int(static_cast<std::uint64_t>(a.f), e->type);
                            return Flow::normal;
                        }
                    }
                    if (e->type->kind == TypeKind::float_ && a.kind == Val::Kind::int_) {
                        // Round to the requested precision before storing the result in a double.
                        if (e->type->bits == 32) {
                            float f = a.type->is_signed ? static_cast<float>(as_i64(a)) : static_cast<float>(as_u64(a));
                            out = make_float(f, e->type);
                        } else {
                            double d = a.type->is_signed ? static_cast<double>(as_i64(a)) : static_cast<double>(as_u64(a));
                            out = make_float(d, e->type);
                        }
                        return Flow::normal;
                    }
                    if (e->type->kind == TypeKind::float_ && a.kind == Val::Kind::float_) {
                        out = make_float(a.f, e->type);
                        return Flow::normal;
                    }
                }
                bailed_ = true;
                return Flow::bail;
            }
            case CallKind::fn: {
                if (!e->item) { bailed_ = true; return Flow::bail; }
                std::vector<Val> args;
                const auto& list = !e->ordered_args.empty() ? e->ordered_args : Slice<Expr*>{};
                if (!list.empty()) {
                    args.reserve(list.size());
                    for (const Expr* ae : list) {
                        Val v;
                        if (eval_expr(ae, env, v) != Flow::normal) return Flow::bail;
                        args.push_back(std::move(v));
                    }
                } else {
                    args.reserve(e->args.size());
                    for (const Arg& a : e->args) {
                        Val v;
                        if (eval_expr(a.value, env, v) != Flow::normal) return Flow::bail;
                        args.push_back(std::move(v));
                    }
                }
                return call_fn(e->item, args, out);
            }
            case CallKind::builtin_method: {
                if (!e->callee || e->callee->kind != ExprKind::field) { bailed_ = true; return Flow::bail; }
                const Expr* recv_e = e->callee->lhs;
                if (e->bmethod == BMethod::copy) {
                    return eval_expr(recv_e, env, out);
                }
                if (e->bmethod == BMethod::len) {
                    Val r;
                    if (eval_expr(recv_e, env, r) != Flow::normal) return Flow::bail;
                    std::size_t n = r.kind == Val::Kind::str ? r.s.size() : r.kind == Val::Kind::list ? r.elems.size() : 0;
                    if (r.kind != Val::Kind::str && r.kind != Val::Kind::list) { bailed_ = true; return Flow::bail; }
                    out = make_int(n, e->type);
                    return Flow::normal;
                }
                if (e->bmethod == BMethod::is_empty) {
                    Val r;
                    if (eval_expr(recv_e, env, r) != Flow::normal) return Flow::bail;
                    bool emp = r.kind == Val::Kind::str ? r.s.empty() : r.kind == Val::Kind::list ? r.elems.empty() : false;
                    if (r.kind != Val::Kind::str && r.kind != Val::Kind::list) { bailed_ = true; return Flow::bail; }
                    out = make_bool(emp, e->type);
                    return Flow::normal;
                }
                if (e->bmethod == BMethod::push && e->args.size() == 1) {
                    Val* slot = eval_place(recv_e, env);
                    if (!slot || slot->kind != Val::Kind::list) { bailed_ = true; return Flow::bail; }
                    Val v;
                    if (eval_expr(e->args[0].value, env, v) != Flow::normal) return Flow::bail;
                    slot->elems.push_back(std::move(v));
                    out = Val{};
                    return Flow::normal;
                }
                if (e->bmethod == BMethod::push_str && e->args.size() == 1) {
                    Val* slot = eval_place(recv_e, env);
                    if (!slot || slot->kind != Val::Kind::str) { bailed_ = true; return Flow::bail; }
                    Val v;
                    if (eval_expr(e->args[0].value, env, v) != Flow::normal) return Flow::bail;
                    slot->s.append(v.s);
                    out = Val{};
                    return Flow::normal;
                }
                if (e->bmethod == BMethod::pop && e->args.empty()) {
                    Val* slot = eval_place(recv_e, env);
                    if (!slot || slot->kind != Val::Kind::list) { bailed_ = true; return Flow::bail; }
                    Val r;
                    r.kind = Val::Kind::opt;
                    r.type = e->type;
                    if (!slot->elems.empty()) {
                        r.elems.push_back(std::move(slot->elems.back()));
                        slot->elems.pop_back();
                    }
                    out = std::move(r);
                    return Flow::normal;
                }
                if (e->bmethod == BMethod::starts_with && e->args.size() == 1) {
                    Val r, a;
                    if (eval_expr(recv_e, env, r) != Flow::normal || eval_expr(e->args[0].value, env, a) != Flow::normal) return Flow::bail;
                    if (r.kind != Val::Kind::str || a.kind != Val::Kind::str) { bailed_ = true; return Flow::bail; }
                    out = make_bool(r.s.size() >= a.s.size() && r.s.compare(0, a.s.size(), a.s) == 0, e->type);
                    return Flow::normal;
                }
                if (e->bmethod == BMethod::ends_with && e->args.size() == 1) {
                    Val r, a;
                    if (eval_expr(recv_e, env, r) != Flow::normal || eval_expr(e->args[0].value, env, a) != Flow::normal) return Flow::bail;
                    if (r.kind != Val::Kind::str || a.kind != Val::Kind::str) { bailed_ = true; return Flow::bail; }
                    out = make_bool(r.s.size() >= a.s.size() && r.s.compare(r.s.size() - a.s.size(), a.s.size(), a.s) == 0, e->type);
                    return Flow::normal;
                }
                if (e->bmethod == BMethod::contains && e->args.size() == 1) {
                    Val r, a;
                    if (eval_expr(recv_e, env, r) != Flow::normal || eval_expr(e->args[0].value, env, a) != Flow::normal) return Flow::bail;
                    if (r.kind == Val::Kind::str && a.kind == Val::Kind::str) {
                        out = make_bool(r.s.find(a.s) != std::string::npos, e->type);
                        return Flow::normal;
                    }
                    bailed_ = true;
                    return Flow::bail;
                }
                if (e->bmethod == BMethod::text_replace && e->args.size() == 2) {
                    Val r, from, to;
                    if (eval_expr(recv_e, env, r) != Flow::normal || eval_expr(e->args[0].value, env, from) != Flow::normal ||
                        eval_expr(e->args[1].value, env, to) != Flow::normal) return Flow::bail;
                    if (r.kind != Val::Kind::str || from.kind != Val::Kind::str || to.kind != Val::Kind::str || from.s.empty()) {
                        bailed_ = true;
                        return Flow::bail;
                    }
                    std::string res;
                    std::size_t pos = 0, f;
                    while ((f = r.s.find(from.s, pos)) != std::string::npos) {
                        res.append(r.s, pos, f - pos);
                        res.append(to.s);
                        pos = f + from.s.size();
                    }
                    res.append(r.s, pos, std::string::npos);
                    out = make_str(std::move(res), e->type);
                    return Flow::normal;
                }
                if (e->bmethod == BMethod::repeat && e->args.size() == 1) {
                    Val r, cnt;
                    if (eval_expr(recv_e, env, r) != Flow::normal || eval_expr(e->args[0].value, env, cnt) != Flow::normal) return Flow::bail;
                    if (r.kind != Val::Kind::str || cnt.kind != Val::Kind::int_) { bailed_ = true; return Flow::bail; }
                    std::uint64_t n = as_u64(cnt);
                    if (n > 100000 || n * r.s.size() > 1000000) { bailed_ = true; return Flow::bail; }
                    std::string res;
                    res.reserve(static_cast<std::size_t>(n) * r.s.size());
                    for (std::uint64_t k = 0; k < n; k++) res.append(r.s);
                    out = make_str(std::move(res), e->type);
                    return Flow::normal;
                }
                if (e->bmethod == BMethod::byte_at && e->args.size() == 1) {
                    Val r, idx;
                    if (eval_expr(recv_e, env, r) != Flow::normal || eval_expr(e->args[0].value, env, idx) != Flow::normal) return Flow::bail;
                    if (r.kind != Val::Kind::str || idx.kind != Val::Kind::int_) { bailed_ = true; return Flow::bail; }
                    std::uint64_t i = as_u64(idx);
                    if (i >= r.s.size()) { bailed_ = true; return Flow::bail; }
                    out = make_int(static_cast<unsigned char>(r.s[static_cast<std::size_t>(i)]), e->type);
                    return Flow::normal;
                }
                if (e->bmethod == BMethod::reverse && e->args.empty()) {
                    Val* slot = eval_place(recv_e, env);
                    if (!slot || slot->kind != Val::Kind::list) { bailed_ = true; return Flow::bail; }
                    std::reverse(slot->elems.begin(), slot->elems.end());
                    out = Val{};
                    return Flow::normal;
                }
                bailed_ = true;
                return Flow::bail;
            }
            case CallKind::prim_static: {
                if (e->prim == PrimMethod::from_bits && e->args.size() == 1) {
                    Val a;
                    if (eval_expr(e->args[0].value, env, a) != Flow::normal) return Flow::bail;
                    if (e->type->kind == TypeKind::float_ && a.kind == Val::Kind::int_) {
                        if (e->type->bits == 64) {
                            double d = 0.0;
                            std::uint64_t b = as_u64(a);
                            std::memcpy(&d, &b, sizeof d);
                            out = make_float(d, e->type);
                            return Flow::normal;
                        }
                        if (e->type->bits == 32) {
                            float f = 0.0f;
                            std::uint32_t b = static_cast<std::uint32_t>(as_u64(a));
                            std::memcpy(&f, &b, sizeof f);
                            out = make_float(static_cast<double>(f), e->type);
                            return Flow::normal;
                        }
                    }
                }
                bailed_ = true;
                return Flow::bail;
            }
            case CallKind::prim_method: {
                if (!e->callee || e->callee->kind != ExprKind::field) { bailed_ = true; return Flow::bail; }
                Val r;
                if (eval_expr(e->callee->lhs, env, r) != Flow::normal) return Flow::bail;
                switch (e->prim) {
                    case PrimMethod::abs:
                        if (r.kind == Val::Kind::float_) { out = make_float(std::fabs(r.f), e->type); return Flow::normal; }
                        if (r.kind == Val::Kind::int_ && r.type->is_signed) {
                            std::int64_t x = as_i64(r);
                            out = make_int(static_cast<std::uint64_t>(x < 0 ? (0ull - static_cast<std::uint64_t>(x)) : static_cast<std::uint64_t>(x)), e->type);
                            return Flow::normal;
                        }
                        break;
                    case PrimMethod::min:
                    case PrimMethod::max:
                        if (e->args.size() == 1) {
                            Val b;
                            if (eval_expr(e->args[0].value, env, b) != Flow::normal) return Flow::bail;
                            if (r.kind == Val::Kind::int_ && b.kind == Val::Kind::int_) {
                                bool pick_r = r.type->is_signed
                                    ? (e->prim == PrimMethod::min ? as_i64(r) <= as_i64(b) : as_i64(r) >= as_i64(b))
                                    : (e->prim == PrimMethod::min ? as_u64(r) <= as_u64(b) : as_u64(r) >= as_u64(b));
                                out = pick_r ? r : b;
                                return Flow::normal;
                            }
                            if (r.kind == Val::Kind::float_ && b.kind == Val::Kind::float_ && !std::isnan(r.f) && !std::isnan(b.f)) {
                                out = make_float(e->prim == PrimMethod::min ? (r.f < b.f ? r.f : b.f) : (r.f > b.f ? r.f : b.f), e->type);
                                return Flow::normal;
                            }
                        }
                        break;
                    case PrimMethod::sqrt:
                        if (r.kind == Val::Kind::float_) { out = make_float(std::sqrt(r.f), e->type); return Flow::normal; }
                        break;
                    case PrimMethod::floor:
                        if (r.kind == Val::Kind::float_) { out = make_float(std::floor(r.f), e->type); return Flow::normal; }
                        break;
                    case PrimMethod::ceil:
                        if (r.kind == Val::Kind::float_) { out = make_float(std::ceil(r.f), e->type); return Flow::normal; }
                        break;
                    case PrimMethod::rint:
                        if (r.kind == Val::Kind::float_) { out = make_float(std::rint(r.f), e->type); return Flow::normal; }
                        break;
                    case PrimMethod::mul_add:
                        if (r.kind == Val::Kind::float_ && e->args.size() == 2) {
                            Val a, b;
                            if (eval_expr(e->args[0].value, env, a) != Flow::normal || eval_expr(e->args[1].value, env, b) != Flow::normal) return Flow::bail;
                            out = make_float(r.type->bits == 32 ? static_cast<double>(std::fma(static_cast<float>(r.f), static_cast<float>(a.f), static_cast<float>(b.f)))
                                                                : std::fma(r.f, a.f, b.f), e->type);
                            return Flow::normal;
                        }
                        break;
                    case PrimMethod::to_bits:
                        if (r.kind == Val::Kind::float_) {
                            if (r.type->bits == 64) {
                                std::uint64_t b = 0;
                                std::memcpy(&b, &r.f, sizeof b);
                                out = make_int(b, e->type);
                                return Flow::normal;
                            }
                            if (r.type->bits == 32) {
                                float f = static_cast<float>(r.f);
                                std::uint32_t b = 0;
                                std::memcpy(&b, &f, sizeof b);
                                out = make_int(b, e->type);
                                return Flow::normal;
                            }
                        }
                        break;
                    case PrimMethod::is_nan:
                        if (r.kind == Val::Kind::float_) { out = make_bool(std::isnan(r.f), e->type); return Flow::normal; }
                        break;
                    case PrimMethod::is_infinite:
                        if (r.kind == Val::Kind::float_) { out = make_bool(std::isinf(r.f), e->type); return Flow::normal; }
                        break;
                    case PrimMethod::is_finite:
                        if (r.kind == Val::Kind::float_) { out = make_bool(std::isfinite(r.f), e->type); return Flow::normal; }
                        break;
                    case PrimMethod::count_ones:
                        if (r.kind == Val::Kind::int_) { out = make_int(static_cast<std::uint64_t>(std::popcount(as_u64(r))), e->type); return Flow::normal; }
                        break;
                    case PrimMethod::leading_zeros:
                        if (r.kind == Val::Kind::int_) {
                            int bits = r.type->is_usize ? 64 : static_cast<int>(r.type->bits);
                            std::uint64_t u = as_u64(r);
                            int lz = (u == 0) ? bits : (std::countl_zero(u) - (64 - bits));
                            out = make_int(static_cast<std::uint64_t>(lz), e->type);
                            return Flow::normal;
                        }
                        break;
                    case PrimMethod::trailing_zeros:
                        if (r.kind == Val::Kind::int_) {
                            int bits = r.type->is_usize ? 64 : static_cast<int>(r.type->bits);
                            std::uint64_t u = as_u64(r);
                            int tz = (u == 0) ? bits : std::countr_zero(u);
                            out = make_int(static_cast<std::uint64_t>(tz), e->type);
                            return Flow::normal;
                        }
                        break;
                    default:
                        break;
                }
                bailed_ = true;
                return Flow::bail;
            }
            default:
                bailed_ = true;
                return Flow::bail;
        }
    }

    bool match_pat(const Pattern* p, const Val& v, Env& env, std::vector<std::pair<const Local*, Val>>& binds, bool& matched) {
        if (!p) return false;
        switch (p->kind) {
            case PatternKind::wildcard:
                matched = true;
                return true;
            case PatternKind::binding:
                if (p->is_mut) return false;
                if (p->local) binds.emplace_back(p->local, v);
                matched = true;
                return true;
            case PatternKind::literal: {
                Val lv;
                if (eval_expr(p->value, env, lv) != Flow::normal) return false;
                if (v.kind != lv.kind) { matched = false; return true; }
                if (v.kind == Val::Kind::str) matched = (v.s == lv.s);
                else if (v.kind == Val::Kind::float_) matched = (v.f == lv.f);
                else matched = (v.bits == lv.bits);
                return true;
            }
            case PatternKind::range: {
                Val lo, hi;
                if (eval_expr(p->value, env, lo) != Flow::normal || eval_expr(p->end, env, hi) != Flow::normal) return false;
                if (v.kind != Val::Kind::int_ && v.kind != Val::Kind::char_ && v.kind != Val::Kind::rune) return false;
                if (v.kind == Val::Kind::int_ && v.type && v.type->is_signed) {
                    std::int64_t x = as_i64(v), a = as_i64(lo), b = as_i64(hi);
                    matched = p->inclusive ? (x >= a && x <= b) : (x >= a && x < b);
                } else {
                    std::uint64_t x = as_u64(v), a = as_u64(lo), b = as_u64(hi);
                    matched = p->inclusive ? (x >= a && x <= b) : (x >= a && x < b);
                }
                return true;
            }
            case PatternKind::none:
                if (v.kind != Val::Kind::opt) return false;
                matched = v.elems.empty();
                return true;
            case PatternKind::variant:
                if (v.kind == Val::Kind::opt && p->type && p->type->kind == TypeKind::optional && p->variant == 1 && p->elems.size() == 1) {
                    if (v.elems.empty()) { matched = false; return true; }
                    return match_pat(p->elems[0], v.elems[0], env, binds, matched);
                }
                return false;
            case PatternKind::tuple: {
                if (v.kind != Val::Kind::tuple || v.elems.size() != p->elems.size()) return false;
                std::size_t mark = binds.size();
                for (std::size_t i = 0; i < p->elems.size(); i++) {
                    bool ok = false;
                    if (!match_pat(p->elems[i], v.elems[i], env, binds, ok)) return false;
                    if (!ok) { binds.resize(mark); matched = false; return true; }
                }
                matched = true;
                return true;
            }
            case PatternKind::or_: {
                std::size_t mark = binds.size();
                for (const Pattern* alt : p->elems) {
                    bool ok = false;
                    if (!match_pat(alt, v, env, binds, ok)) return false;
                    if (ok) { matched = true; return true; }
                    binds.resize(mark);
                }
                matched = false;
                return true;
            }
            default:
                return false;
        }
    }

    const Program& prog_;
    const Names& names_;
    std::uint64_t steps_ = 0;
    int depth_ = 0;
    bool bailed_ = false;
    Val return_val_;
    Val break_val_;
    std::string stdout_buf_;
    std::string stderr_buf_;
    std::unordered_map<const Item*, Val> consts_;
};

}  // namespace

bool try_fast_eval(const Program& program, const Sources&, const Names& names, int& out_status) {
    FastEval ev(program, names);
    return ev.run(out_status);
}

}  // namespace calx
