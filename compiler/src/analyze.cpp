#include "analyze.h"

#include <algorithm>
#include <cctype>
#include <chrono>
#include <cstdio>
#include <cstdlib>
#include <filesystem>
#include <functional>
#include <map>
#include <optional>
#include <set>
#include <string_view>
#include <tuple>
#include <unordered_map>
#include <unordered_set>

#include "contracts.h"
#include "emit.h"
#include "record.h"
#include "term.h"

namespace calx {

namespace {

namespace fs = std::filesystem;

// What's found comes from three places. The C the emitter writes says where memory is taken and what's
// copied whole, as contracts.cpp reads it, since what the emitter leaves out isn't in it. The checked
// program says where in the source that is, and which loops there are. And clang says what it did with
// each loop.

struct Loop {
    Span span;
    std::uint32_t first = 0, last = 0;  // its lines
    bool inner = true;                  // it has no loop in it
    bool simd = false;                  // its body uses vectors itself
    const Item* fn = nullptr;
};

struct Finding {
    Span span;
    const char* kind;
    const char* basis;  // `static`, or `guess` for advice that measuring may not bear out
    std::string fn;
    std::string message;
    std::vector<std::pair<const char*, std::string>> values;  // each value as JSON
};

// How many bytes a stack frame takes before it's worth a line, and a value that's copied whole.
constexpr long long kBigFrame = 4096;
constexpr std::uint64_t kBigCopy = 64;
// How many elements a `parallel for` over constants needs before nothing's said of it.
constexpr std::uint64_t kSmallParallel = 256;

// A path on Linux can have bytes that aren't UTF-8, which JSON has no way to write.
std::string json_text(std::string_view s) {
    std::string out = "\"";
    std::size_t bad = utf8_error(s);
    for (std::size_t i = 0; i < s.size(); i++) {
        if (i == bad) {
            out += "\xEF\xBF\xBD";
            std::size_t next = utf8_error(s.substr(i + 1));
            bad = next == std::string_view::npos ? next : i + 1 + next;
            continue;
        }
        char ch = s[i];
        unsigned char c = static_cast<unsigned char>(ch);
        if (c == '"' || c == '\\') {
            out += '\\';
            out += ch;
        } else if (c < 0x20) {
            char buf[8];
            std::snprintf(buf, sizeof buf, "\\u%04x", c);
            out += buf;
        } else {
            out += ch;
        }
    }
    return out + "\"";
}

bool starts(std::string_view s, std::string_view with) { return s.substr(0, with.size()) == with; }

bool is_word(char c) { return std::isalnum(static_cast<unsigned char>(c)) || c == '_'; }

// What can take memory by the runtime's table, and isn't worth a line: a terminal's buffer, the threads that
// every `parallel for` shares, a debug build's notes on locks, and a queue's wait, which takes some only
// while std.schedule runs it.
constexpr std::string_view kNotWorthALine[] = {"cx_print_*", "cx_format_*", "cx_out_*", "cx_parallel", "cx_parallel_on", "cx_set_workers",
                                               "cx_sync_order_*", "cx_queue_wait*"};
// The table has what's about signals and the terminal as one, and these only look at a few numbers.
constexpr std::string_view kTakesNone[] = {"cx_signal_take", "cx_signal_pending", "cx_term_size", "cx_term_cooked"};
// What these note, for the order of locks, is a debug build's alone.
constexpr std::string_view kDebugOnly[] = {"std_sync__Lock__take", "std_sync__Lock__take_brief", "std_sync__Lock__try_take",
                                           "std_sync__Lock__wait_for", "std_sync__before", "std_sync__held"};
bool is_debug_only(std::string_view f) { return std::find(std::begin(kDebugOnly), std::end(kDebugOnly), f) != std::end(kDebugOnly); }

// A C function's name without the module a declaration of it is in: `std_fs__cx_fs_open` is
// `cx_fs_open`.
std::string_view runtime_name(std::string_view name) {
    std::size_t at = name.find("__cx_");
    return at == std::string_view::npos ? name : name.substr(at + 2);
}

// Whether one of the runtime's functions, or of C's own, takes memory or may, as the contracts have it.
bool allocates(std::string_view name) {
    static const std::unordered_set<std::string_view> all = [] {
        // Text that's put together begins with `cx_fmt_begin`, and what comes after it writes into that.
        std::unordered_set<std::string_view> s = {"cx_fmt_begin", "malloc", "calloc", "realloc", "strdup"};
        for (const RuntimeRow& r : runtime_rows()) {
            if (r.does.find('a') == std::string_view::npos) continue;
            for (std::size_t at = 0; at < r.names.size();) {
                std::size_t e = std::min(r.names.find(' ', at), r.names.size());
                std::string_view n = r.names.substr(at, e - at);
                at = e + 1;
                bool out = std::any_of(std::begin(kNotWorthALine), std::end(kNotWorthALine), [&](std::string_view k) {
                    return k.back() == '*' ? starts(n, k.substr(0, k.size() - 1)) : n == k;
                });
                if (!out && !n.empty()) s.insert(n);
            }
        }
        for (std::string_view n : kTakesNone) s.erase(n);
        return s;
    }();
    return all.count(runtime_name(name)) != 0;
}

// A function in a piece of C.
struct CFn {
    std::string_view name;
    std::size_t at = 0, end = 0;  // where its definition starts, and where it's over
};

// The name a definition's line defines: what's before the first `(` past its attributes.
std::string_view defined(std::string_view l) {
    std::size_t i = 0;
    while (i < l.size()) {
        if (l[i] == '(') {
            std::size_t e = i;
            while (e > 0 && l[e - 1] == ' ') e--;
            std::size_t b = e;
            while (b > 0 && is_word(l[b - 1])) b--;
            std::string_view name = l.substr(b, e - b);
            if (name != "__attribute__" && name != "__declspec") return name;
            int depth = 0;
            for (; i < l.size(); i++) {
                if (l[i] == '(') depth++;
                if (l[i] == ')' && --depth == 0) break;
            }
        }
        i++;
    }
    return {};
}

// The functions of some C. The emitter starts each definition at the edge, with its `{` last on the line
// unless all of it is on that line, and closes it with a `}` at the edge.
std::vector<CFn> functions(std::string_view s) {
    std::vector<CFn> out;
    bool in_fn = false;
    for (std::size_t at = 0; at < s.size();) {
        std::size_t end = std::min(s.find('\n', at), s.size());
        std::string_view l = s.substr(at, end - at);
        std::size_t next = std::min(end + 1, s.size());
        if (in_fn) {
            if (!l.empty() && l[0] == '}') {
                out.back().end = next;
                in_fn = false;
            }
        } else if (!l.empty() && is_word(l[0]) && !starts(l, "typedef") && !starts(l, "struct") && !starts(l, "union") && !starts(l, "enum") &&
                   !starts(l, "extern") && l.find(") {") != std::string_view::npos) {
            std::string_view name = defined(l);
            if (!name.empty()) {
                out.push_back({name, at, next});
                in_fn = l.back() != '}';
            }
        }
        at = next;
    }
    return out;
}

// Why clang left a loop as it was, the most telling first: its name for the reason, and what that
// means for a Calx loop.
struct Reason {
    std::string_view name;
    const char* text;
};
constexpr const char* kEarly = "an index check or a `break` can end it early; clang drops the check of an index it sees is in range, as the loop's own variable is up to `len()`";
constexpr Reason kReasons[] = {
    {"CantReorderFPOps", "it adds floats in order, which vectors wouldn't; keep the sums in the lanes of an `f32x8` and add those up after it"},
    {"UnsafeDep", "a pass reads what an earlier one wrote"},
    {"CantIdentifyArrayBounds", "it reads at an index that it reads from memory too"},
    {"CantVectorizeLibcall", "each pass calls a function that isn't inlined"},
    {"CantVectorizeCall", "each pass calls a function that isn't inlined"},
    {"NonReductionValueUsedOutsideLoop", "a value a pass works out is used after the loop, and isn't a sum, a least or a greatest"},
    {"NoConditionLoadForEarlyExitLoop", kEarly},
    {"UnsupportedUncountableLoop", kEarly},
    {"UnknownLatchExitCountEarlyExitLoop", kEarly},
    {"EarlyExitLoop", kEarly},
    {"CantComputeNumberOfIterations", "how many passes it takes isn't known before the first"},
    {"NoInductionVariable", "nothing in it counts the passes"},
    {"VectorizationNotBeneficial", "clang reckons vectors would be slower"},
    {"InterleavingNotBeneficialAndDisabled", "clang reckons vectors would be slower"},
    {"NoCFGForSelect", "it has a branch that can't be a choice between two values"},
    {"CantVectorizeInstructionReturnType", "it works on a type that has no vectors"},
    {"CantVectorizeInstruction", "it has an operation that vectors don't"},
};

// One of the records clang writes about what its optimizer did.
struct Record {
    std::string type, pass, name, file, text;
    std::uint32_t line = 0;
};

void add_utf8(std::string& out, std::uint32_t c) {
    if (c < 0x80) {
        out += static_cast<char>(c);
        return;
    }
    int more = c < 0x800 ? 1 : c < 0x10000 ? 2 : 3;
    out += static_cast<char>((more == 1 ? 0xC0 : more == 2 ? 0xE0 : 0xF0) | (c >> (6 * more)));
    while (more-- > 0) out += static_cast<char>(0x80 | ((c >> (6 * more)) & 0x3F));
}

// A YAML value as clang writes it on one line: bare, in single quotes, where `''` is a quote, or, for
// one with letters past ASCII, in double quotes, with YAML's escapes for what can't be seen.
std::string yaml_value(std::string_view v) {
    while (!v.empty() && v.front() == ' ') v.remove_prefix(1);
    while (!v.empty() && (v.back() == ' ' || v.back() == '\r')) v.remove_suffix(1);
    if (v.size() < 2 || (v.front() != '\'' && v.front() != '"')) return std::string(v);
    char quote = v.front();
    v = v.substr(1, v.size() - 2);
    std::string out;
    for (std::size_t i = 0; i < v.size(); i++) {
        if (quote == '"' && v[i] == '\\' && i + 1 < v.size()) {
            char c = v[++i];
            std::size_t digits = c == 'x' ? 2 : c == 'u' ? 4 : c == 'U' ? 8 : 0;
            if (digits) {
                add_utf8(out, static_cast<std::uint32_t>(std::strtoul(std::string(v.substr(i + 1, digits)).c_str(), nullptr, 16)));
                i += digits;
                continue;
            }
            constexpr std::string_view kLetters = "0abtnvfre_NLP";
            constexpr std::uint32_t kStandFor[] = {0, 7, 8, 9, 10, 11, 12, 13, 27, 0xA0, 0x85, 0x2028, 0x2029};
            std::size_t k = kLetters.find(c);
            if (k == std::string_view::npos) out += c;
            else add_utf8(out, kStandFor[k]);
            continue;
        }
        out += v[i];
        if (quote == '\'' && v[i] == '\'' && i + 1 < v.size() && v[i + 1] == '\'') i++;
    }
    return out;
}

// The records in the file clang wrote. Its place can go over two lines, and there may be none.
std::vector<Record> read_records(std::string_view s) {
    std::vector<Record> out;
    bool in_args = false;
    std::size_t at = 0;
    while (at < s.size()) {
        std::size_t e = s.find('\n', at);
        if (e == std::string_view::npos) e = s.size();
        std::string_view l = s.substr(at, e - at);
        at = e + 1;
        if (starts(l, "--- !")) {
            out.push_back({});
            out.back().type = yaml_value(l.substr(5));
            in_args = false;
            continue;
        }
        if (out.empty()) continue;
        Record& r = out.back();
        if (starts(l, "Pass:")) r.pass = yaml_value(l.substr(5));
        else if (starts(l, "Name:")) r.name = yaml_value(l.substr(5));
        else if (starts(l, "Args:")) in_args = true;
        else if (!in_args) {
            std::size_t f = l.find("File: ");
            if (f != std::string_view::npos && starts(l, "DebugLoc:")) {
                std::string_view v = l.substr(f + 6);
                std::size_t end = v.size();
                if (!v.empty() && v[0] == '\'') {
                    end = 1;
                    while (end < v.size() && (v[end] != '\'' || (end + 1 < v.size() && v[end + 1] == '\''))) end += v[end] == '\'' ? 2 : 1;
                    end = std::min(end + 1, v.size());
                } else if (!v.empty() && v[0] == '"') {
                    end = 1;
                    while (end < v.size() && v[end] != '"') end += v[end] == '\\' ? 2 : 1;
                    end = std::min(end + 1, v.size());
                } else {
                    end = std::min(v.find(','), v.size());
                }
                r.file = yaml_value(v.substr(0, end));
            }
            std::size_t n = l.find("Line: ");
            if (n != std::string_view::npos) r.line = static_cast<std::uint32_t>(std::atoi(std::string(l.substr(n + 6, 10)).c_str()));
        } else if (starts(l, "  - ")) {
            std::size_t c = l.find(':');
            if (c != std::string_view::npos && !starts(l, "  - Callee") && !starts(l, "  - Caller")) r.text += yaml_value(l.substr(c + 1));
        }
    }
    return out;
}

// How a value lies in C, as the emitter's structs have it: how many bytes it takes, what its address is a
// multiple of, and `rank`, the alignment the emitter sorts fields by, which isn't always the same.
struct Layout {
    std::uint64_t size = 0, align = 1, rank = 1;
};
Layout layout_of(const Type* t);

// One value after another: in the order they're declared for `@repr(c)`, and with the largest rank first
// for all else.
template <class Types>
Layout one_by_one(const Types& types, bool declared) {
    std::vector<Layout> parts;
    for (const Type* x : types) parts.push_back(layout_of(x));
    if (!declared) std::stable_sort(parts.begin(), parts.end(), [](const Layout& a, const Layout& b) { return a.rank > b.rank; });
    Layout all;
    for (const Layout& p : parts) {
        all.size = (all.size + p.align - 1) / p.align * p.align + p.size;
        all.align = std::max(all.align, p.align);
        all.rank = std::max(all.rank, p.rank);
    }
    all.size = (all.size + all.align - 1) / all.align * all.align;
    return all;
}

Layout layout_of(const Type* t) {
    auto number = [](std::uint64_t n) { return Layout{n, n, n}; };
    auto words = [](std::uint64_t n) { return Layout{n * 8, 8, 8}; };
    switch (t->kind) {
        case TypeKind::bool_: return number(1);
        case TypeKind::int_: return number(t->is_usize ? 8 : static_cast<std::uint64_t>(t->bits) / 8);
        case TypeKind::float_: return number(static_cast<std::uint64_t>(t->bits) / 8);
        case TypeKind::char_: return number(2);
        case TypeKind::rune: return number(4);
        case TypeKind::simd: return number(simd_bytes(t));
        case TypeKind::handle: return {8, 4, 8};
        case TypeKind::str:
        case TypeKind::dyn: return words(2);
        case TypeKind::string: return words(3);
        case TypeKind::list: return words(t->boxed || t->shared ? 1 : t->arena_list ? 4 : 3);
        case TypeKind::deque:
        case TypeKind::slot_map: return words(4);
        case TypeKind::map:
        case TypeKind::set:
            switch (t->table) {
                case TableKind::sorted: return words(5);
                case TableKind::fastutil: return words(6);
                case TableKind::java: return words(7);
                case TableKind::linked: return words(3);
                default: return words(4);
            }
        case TypeKind::array: {
            Layout l = layout_of(t->elem);
            l.size *= t->length;
            return l;
        }
        case TypeKind::optional: {
            Layout l = layout_of(t->elem);
            // A box's own address says whether there's one.
            if (t->elem->kind != TypeKind::list || !(t->elem->boxed || t->elem->shared)) l.size += l.align;
            return l;
        }
        case TypeKind::tuple: return one_by_one(t->elems, false);
        case TypeKind::struct_: {
            std::vector<const Type*> types;
            for (const FieldDecl& f : t->item->fields) types.push_back(f.resolved);
            if (!t->item->c_union) return one_by_one(types, t->item->repr_c);
            Layout all;
            for (const Type* x : types) {
                Layout l = layout_of(x);
                all.size = std::max(all.size, l.size);
                all.align = std::max(all.align, l.align);
                all.rank = std::max(all.rank, l.rank);
            }
            all.size = (all.size + all.align - 1) / all.align * all.align;
            return all;
        }
        case TypeKind::enum_: {
            Layout tag = layout_of(t->repr);
            if (!t->has_data) return tag;
            Layout most;
            for (const VariantDecl& v : t->item->variants) {
                Layout l = one_by_one(v.types, false);
                most.size = std::max(most.size, l.size);
                most.align = std::max(most.align, l.align);
                most.rank = std::max(most.rank, l.rank);
            }
            Layout all{0, std::max(tag.align, most.align), std::max(tag.rank, most.rank)};
            std::uint64_t to = (tag.size + most.align - 1) / most.align * most.align;
            most.size = (most.size + most.align - 1) / most.align * most.align;
            all.size = (to + most.size + all.align - 1) / all.align * all.align;
            return all;
        }
        case TypeKind::unit:
        case TypeKind::never:
        case TypeKind::error:
        case TypeKind::param:
        case TypeKind::length: return {};
        default: return words(1);  // an address, or a handle to something of the runtime's
    }
}

class Analysis {
public:
    Analysis(const Program& program, const Sources& sources, const Names& names, const std::vector<CFile>& files, const Toolchain& tc,
             const AnalyzeOptions& options)
        : prog_(program), sources_(sources), names_(names), files_(files), tc_(tc), opt_(options) {}

    int run() {
        for (std::uint32_t id = 1; id <= sources_.count(); id++) paths_.emplace(as_emitted(sources_.file(id).path), id);
        own_ = folder(opt_.own);
        for (const std::string& dir : opt_.others) others_.push_back(folder(dir));
        for (const Item* f : prog_.fns) {
            if (!f->c_name.empty()) items_.emplace(f->c_name, f);
        }
        for (const Item* f : prog_.fns) {
            if (f->body && is_ours(f)) walk_fn(f);
        }
        find_looped();
        read_c();
        find_cycles();
        std::string why;
        if (!ask_clang(why)) {
            std::fprintf(stderr, "calx: %s\n", why.c_str());
            return 1;
        }
        judge_loops();
        sort_findings();
        if (opt_.json) print_json();
        else print_text();
        return 0;
    }

private:
    // --- places ------------------------------------------------------------------------------

    // A path as `#line` has it.
    static std::string as_emitted(const std::string& path) {
        std::error_code ec;
        fs::path p = fs::absolute(path, ec);
        std::string s = (ec ? fs::path(path) : p).generic_string();
        for (char& c : s) {
            if (static_cast<unsigned char>(c) < 0x20) c = '_';
        }
        return s;
    }

    bool is_own(const Module* m) const {
        if (!m || m->builtin || m->file == 0) return false;
        if (opt_.all) return true;
        if (!m->name.parts.empty() && names_.text(m->name.parts[0]) == "std") return false;
        // A package can be in the folder of another, as an example is that uses the package it's in, so
        // it's of the one whose folder is the closest around it.
        std::string path = fs::path(as_emitted(sources_.file(m->file).path)).lexically_normal().generic_string();
        std::size_t own = !own_.empty() && starts(path, own_) ? own_.size() : 0;
        return std::none_of(others_.begin(), others_.end(), [&](const std::string& d) { return d.size() > own && starts(path, d); });
    }

    // A folder's whole path, with a `/` at its end.
    static std::string folder(const std::string& dir) {
        if (dir.empty()) return "";
        std::string d = fs::path(as_emitted(dir)).lexically_normal().generic_string();
        if (d.back() != '/') d += '/';
        return d;
    }

    // Whether a function is of the code the report is about: the program's own, without what its
    // attributes generate, or with `--all` everything's.
    bool is_ours(const Item* f) const {
        if (!f->module || f->module->builtin || f->span.file == 0) return false;
        return opt_.all || (is_own(f->module) && sources_.file(f->span.file).generated_at.file == 0);
    }

    // What the checker makes itself may have no place.
    std::uint32_t line_of(Span s) const { return s.file ? sources_.file(s.file).position(s.begin).first : 0; }

    // A whole line, without the space around it, for what has no better place.
    Span line_span(std::uint32_t file, std::uint32_t line) const {
        const SourceFile& f = sources_.file(file);
        Span s;
        s.file = file;
        if (line == 0 || line > f.line_starts.size()) return s;
        std::size_t b = f.line_starts[line - 1], e = b;
        while (e < f.text.size() && f.text[e] != '\n') e++;
        while (b < e && (f.text[b] == ' ' || f.text[b] == '\t')) b++;
        while (e > b && (f.text[e - 1] == '\r' || f.text[e - 1] == ' ')) e--;
        s.begin = static_cast<std::uint32_t>(b);
        s.end = static_cast<std::uint32_t>(e);
        return s;
    }

    std::string fn_name(const Item* f) const {
        while (f->is_closure && f->closure_in) f = f->closure_in;
        std::string s;
        if (f->impl_type) s = std::string(f->impl_type->name) + ".";
        return s + std::string(names_.text(f->name));
    }

    std::string full_name(const Item* f) const {
        std::string s;
        if (f->module) {
            for (Name n : f->module->name.parts) s += std::string(names_.text(n)) + ".";
        }
        return s + fn_name(f);
    }

    void add(Span at, const char* kind, const char* basis, std::string fn, std::string message,
             std::vector<std::pair<const char*, std::string>> values = {}) {
        if (at.file == 0) return;
        // Code an attribute generated is shown at the attribute, as an error in it is.
        if (sources_.file(at.file).generated_at.file != 0) {
            const SourceFile& g = sources_.file(at.file);
            message += ", in line " + std::to_string(g.position(at.begin).first) + " of the code the attribute generates";
            while (sources_.file(at.file).generated_at.file != 0) at = sources_.file(at.file).generated_at;
        }
        // The instances of a generic function are at the same places.
        std::string key = std::to_string(at.file) + ":" + std::to_string(at.begin) + ":" + std::to_string(at.end) + ":" + kind + ":" + message;
        if (!seen_.insert(std::move(key)).second) return;
        found_.push_back({at, kind, basis, std::move(fn), std::move(message), std::move(values)});
    }

    // --- the checked program -----------------------------------------------------------------

    struct Walk {
        const Item* fn;
        std::vector<Loop*> in;     // the loops around it, from the outside in
        const Expr* up = nullptr;  // the expression it's in
        bool nested = false;       // in a closure or a `parallel for`, which may run on other threads
    };

    // Where an expression is.
    struct Around {
        std::size_t loops = 0;     // how many loops of its function it's in
        const Expr* up = nullptr;  // the expression it's in, but for a closure's body
    };

    void walk_fn(const Item* f) {
        walk(f->body, Walk{f, {}, nullptr, false});
        find_lone_queues(f);
    }

    static const Item* drop_of(const Local* l) {
        const Type* t = l->type;
        return t && t->kind == TypeKind::struct_ && t->item ? t->item->drop_fn : nullptr;
    }

    void walk_drops(const Slice<Local*>& locals, const Walk& w) {
        for (const Local* l : locals) {
            if (const Item* drop = drop_of(l)) calls_.push_back({w.fn, drop, !w.in.empty()});
        }
    }

    void walk(Block* b, const Walk& w) {
        walk_drops(b->drops, w);
        for (std::size_t i = 0; i < b->stmts.size(); i++) {
            Stmt* s = b->stmts[i];
            look_at(s, w);
            walk_drops(s->drops, w);
            const Stmt* then = i + 1 < b->stmts.size() ? b->stmts[i + 1] : nullptr;
            look_at_join(s, then ? (then->kind == StmtKind::expr ? then->value : nullptr) : b->tail, w);
            for (Expr* x : {s->value, s->target, s->else_, s->pool, s->step, s->zip_with, s->range_of, s->text_sep}) {
                if (x) walk(x, w);
            }
            if (s->else_block) walk(s->else_block, w);
            if (s->cond && s->kind != StmtKind::while_) walk(s->cond, w);
            if (s->body) {
                Walk body = w;
                body.in.push_back(add_loop(s->span, s->body->span, w));
                body.nested = body.nested || s->is_parallel;
                if (s->cond && s->kind == StmtKind::while_) walk(s->cond, body);
                if (s->iter_next) look_at(s->iter_next, body);  // the range itself runs only once
                walk_drops(s->pass_drops, body);
                walk(s->body, body);
            }
        }
        if (b->tail) {
            look_at_copy(b->tail, w);
            walk(b->tail, w);
        }
    }

    Loop* add_loop(Span at, Span body, const Walk& w) {
        for (Loop* l : w.in) l->inner = false;
        auto& l = loops_[{at.file, at.begin}];
        l.span = at;
        l.span.end = std::max(at.begin, std::min(at.end, body.begin));
        while (at.file && l.span.end > l.span.begin && sources_.file(at.file).text[l.span.end - 1] == ' ') l.span.end--;
        l.first = line_of(at);
        Span end = body;
        end.begin = body.end > body.begin ? body.end - 1 : body.end;
        l.last = line_of(end);
        l.fn = w.fn;
        return &l;
    }

    void walk(Expr* e, const Walk& w) {
        if (e->type && e->type->kind == TypeKind::simd) {
            for (Loop* l : w.in) l->simd = true;
        }
        around_[e] = {w.in.size(), w.up};
        look_at(e, w);
        walk_drops(e->parts->let_drops, w);
        for (const MatchArm& arm : e->parts->arms) walk_drops(arm.drops, w);
        if (e->kind == ExprKind::loop) {
            Walk in = w;
            in.up = e;
            in.in.push_back(add_loop(e->span, e->block->span, w));
            walk(e->block, in);
            return;
        }
        Walk in = w;
        in.up = e->kind == ExprKind::closure ? nullptr : e;
        in.nested = w.nested || e->kind == ExprKind::closure;
        each_child(e, [&](Expr* x) { walk(x, in); }, [&](Block* b) { walk(b, in); });
    }

    void look_at(const Expr* e, const Walk& w) {
        for (const Expr* x : e->parts->elems) {
            if (x) look_at_copy(x, w);  // a field left out has none
        }
        for (const MatchArm& a : e->parts->arms) {
            if (a.body) look_at_copy(a.body, w);
        }
        if (e->kind != ExprKind::call) return;
        if (e->item && (e->call == CallKind::fn || e->call == CallKind::method || e->bmethod == BMethod::thread_spawn)) {
            calls_.push_back({w.fn, e->item, !w.in.empty()});
        }
        const Slice<Param>* params = e->item ? &e->item->params : nullptr;
        const Slice<Expr*>& given = e->ordered_args;
        for (std::size_t i = 0; i < std::max(given.size(), e->args.size()); i++) {
            const Expr* x = i < given.size() ? given[i] : e->args[i].value;
            // A function looks at what it's given where that is, unless it takes it.
            bool taken = params ? i < params->size() && (*params)[i].mode == ParamMode::own : e->call != CallKind::builtin;
            if (x && taken) look_at_copy(x, w);
        }
        // One whose result is used, such as a ticket's number, can't wait until after the loop.
        if (counts(e->bmethod) && !w.in.empty() && unused_.count(e)) {
            add(e->span, "synchronization", "guess", fn_name(w.fn),
                "changes a number other threads share on each pass of a loop; work it out in a variable of its own, and change the shared one "
                "once after the loop",
                {{"loops", std::to_string(w.in.size())}});
        }
    }

    static bool counts(BMethod m) {
        switch (m) {
            case BMethod::ptr_atomic_fetch_add_relaxed: case BMethod::ptr_atomic_fetch_add_acq_rel:
            case BMethod::ptr_atomic_fetch_sub_relaxed: case BMethod::ptr_atomic_fetch_sub_acq_rel:
            case BMethod::ptr_atomic_fetch_or_acq_rel: case BMethod::ptr_atomic_fetch_and_acq_rel: return true;
            default: return false;
        }
    }

    void look_at(Stmt* s, const Walk& w) {
        if (s->kind == StmtKind::assign && s->target->kind == ExprKind::name && !s->target->local) {  // `_ = e`
            const Expr* value = s->value;
            while (value && (value->kind == ExprKind::block || value->kind == ExprKind::unsafe_block)) value = value->block->tail;
            if (value) unused_.insert(value);
        }
        if (s->local && s->local->stack_parts) on_stack_.insert(s->local->stack_parts);
        if (s->value && s->kind != StmtKind::expr && s->kind != StmtKind::for_) look_at_copy(s->value, w);
        if (s->is_parallel && s->value && s->value->kind == ExprKind::range && s->value->lhs && s->value->rhs &&
            s->value->lhs->has_bits && s->value->rhs->has_bits) {
            std::uint64_t a = s->value->lhs->const_bits, b = s->value->rhs->const_bits;
            const Type* t = s->value->lhs->type;
            bool any = t && t->is_signed ? static_cast<std::int64_t>(b) > static_cast<std::int64_t>(a) : b > a;
            std::uint64_t n = any ? b - a : 0;
            if (s->value->inclusive && (any || a == b)) n += n != UINT64_MAX;
            if (n <= kSmallParallel) {
                add(s->span, "synchronization", "guess", fn_name(w.fn),
                    "goes over " + std::to_string(n) + (n == 1 ? " element" : " elements") +
                        " with several threads; unless each takes a while, starting and waiting for them takes longer than a plain `for`",
                    {{"elements", std::to_string(n)}});
            }
        }
    }

    // `let t = Thread.spawn(...)` with `j`, `t.join()`, right after it.
    void look_at_join(Stmt* a, const Expr* j, const Walk& w) {
        if (a->kind != StmtKind::let || !a->local || !a->value || !j) return;
        Expr* made = a->value;
        while (made->kind == ExprKind::unsafe_block && made->block->stmts.empty() && made->block->tail) made = made->block->tail;
        if (made->kind != ExprKind::call || made->bmethod != BMethod::thread_spawn) return;
        if (j->kind != ExprKind::call || j->bmethod != BMethod::thread_join || !j->callee || !j->callee->lhs) return;
        if (j->callee->lhs->local != a->local) return;
        add(made->span, "synchronization", "guess", fn_name(w.fn),
            "starts a thread and waits for it at once, so nothing runs beside it; a call does the same without one");
    }

    static bool is_place(const Expr* e) {
        while (e->kind == ExprKind::field || e->kind == ExprKind::index) {
            if (!e->lhs) return false;
            e = e->lhs;
        }
        return (e->kind == ExprKind::name || e->kind == ExprKind::self) && e->local;
    }

    // A place whose value is given to something that keeps it, so all of it is copied. The C says so of
    // what's far over the least that counts, moved values too, and of a value just that size only this does.
    void look_at_copy(const Expr* e, const Walk& w) {
        if (e->type && is_copy(e->type) && is_place(e)) copied(w.fn, e->type, e->span, w.in.size());
    }

    void copied(const Item* fn, const Type* t, Span at, std::size_t loops) {
        std::uint64_t size = layout_of(t).size;
        if (size < kBigCopy) return;
        std::string what = "whole `" + std::string(t->name) + "`, " + std::to_string(size) + " bytes";
        add(at, "copy", "static", fn_name(fn),
            (is_copy(t) ? "copies a " + what : "moves a " + what + ", which copies them") + (loops ? ", in a loop" : in_looped(fn)),
            {{"bytes", std::to_string(size)}, {"loops", std::to_string(loops)}});
    }

    // A queue whose two ends never leave the function that made it: no other thread can have one,
    // so its lock and its memory for each message do nothing a `Deque` doesn't.
    void find_lone_queues(const Item* f) {
        std::vector<Stmt*> lets;
        std::unordered_map<const Local*, int> named, called;
        std::unordered_map<const Local*, std::vector<const Local*>> senders;
        std::unordered_set<const Expr*> kept;
        auto on_expr = [&](auto& self, auto& on_block, Expr* e, bool nested) -> void {
            if (e->kind == ExprKind::name && e->local) named[e->local]++;
            if (e->kind == ExprKind::call && e->callee && e->callee->lhs && e->callee->lhs->kind == ExprKind::name && !nested) {
                BMethod m = e->bmethod;
                const Local* l = e->callee->lhs->local;
                if (m == BMethod::queue_send || m == BMethod::queue_next || m == BMethod::queue_wait || m == BMethod::queue_wait_for ||
                    m == BMethod::queue_close || (m == BMethod::queue_sender && kept.count(e)))
                    called[l]++;
            }
            bool in = nested || e->kind == ExprKind::closure;
            each_child(e, [&](Expr* x) { self(self, on_block, x, in); }, [&](Block* b) { on_block(self, on_block, b, in); });
        };
        auto on_block = [&](auto& expr, auto& self, Block* b, bool nested) -> void {
            for (Stmt* s : b->stmts) {
                if (s->kind == StmtKind::let && s->local && s->value && s->value->type && !nested) {
                    if (s->value->type->kind == TypeKind::receiver && s->value->kind == ExprKind::call && s->value->call == CallKind::construct)
                        lets.push_back(s);
                    const Expr* v = s->value;
                    if (v->kind == ExprKind::call && v->bmethod == BMethod::queue_sender && v->callee && v->callee->lhs && v->callee->lhs->local) {
                        senders[v->callee->lhs->local].push_back(s->local);
                        kept.insert(v);
                    }
                }
                bool in = nested || s->is_parallel;
                for (Expr* x : {s->value, s->target, s->else_, s->cond, s->pool, s->step, s->zip_with, s->range_of, s->text_sep}) {
                    if (x) expr(expr, self, x, nested);
                }
                if (s->else_block) self(expr, self, s->else_block, nested);
                if (s->body) self(expr, self, s->body, in);
            }
            if (b->tail) expr(expr, self, b->tail, nested);
        };
        on_block(on_expr, on_block, f->body, false);
        auto stays = [&](const Local* l) { return named[l] == called[l]; };
        for (Stmt* s : lets) {
            if (!stays(s->local)) continue;
            bool all = true;
            for (const Local* t : senders[s->local]) all = all && stays(t);
            if (!all) continue;
            add(s->value->span, "synchronization", "guess", fn_name(f),
                "makes a queue between threads, but neither end leaves this function; a `Deque` does the same without its lock");
        }
    }

    // --- the order of locks ------------------------------------------------------------------

    // Which lock is taken while another is held, through calls, and whether two are taken in both orders.
    // Two uses are of one lock only where the program shows it: a `Global` by its type, and a `Lock` by the
    // variable or parameter it's in and the fields to it, past `share()`. A function's parameters become
    // what each call gives for them. Any other lock, such as one in a list, is left out.
    struct Lock {
        std::size_t id = 0;  // the same for the same lock
        const Type* global = nullptr;
        const Local* root = nullptr;
        std::vector<std::uint32_t> fields;
        std::pair<const Type*, std::uint32_t> field{};  // the type it's a field of, and which, if it's one
        std::string name;  // as the code there has it: the variable, and each step from it in `steps`
        std::string steps;
        bool operator==(const Lock& o) const { return id == o.id; }
    };
    static constexpr std::uint32_t kBoxed = UINT32_MAX;  // the step from a `Box` or a `Shared` to its value
    static constexpr std::size_t kMostOrders = 1000;     // for one function, so that no program takes long

    // Which way was gone at each `if` and `match` on the way somewhere in a function: a call of it goes only
    // one of them.
    using Ways = std::vector<std::pair<const Expr*, std::uint32_t>>;
    struct Taken {
        Lock lock;
        Span at;
        Span by;  // the same, or the call in this function that comes to it
        Ways ways;
    };
    struct Order {
        Lock held, taken;
        Span held_at, taken_at;
        Span by;                       // where the function that holds the one takes the other, or calls what does
        const Item* fn = nullptr;      // that function
        Ways ways;
        Span call = {};                // the call that comes to that function, for a caller of it
        const Item* caller = nullptr;  // the function that has it
        std::pair<std::size_t, std::size_t> locks() const { return {held.id, taken.id}; }
    };
    // One of each is enough, for each way it's come to.
    struct Orders {
        std::vector<Order> all;
        std::set<std::pair<std::pair<std::size_t, std::size_t>, Ways>> has;
        bool add(Order o, std::size_t limit = kMostOrders) {
            auto key = std::pair{o.locks(), o.ways};
            if (all.size() >= limit) return has.count(key) != 0;
            if (has.insert(std::move(key)).second) all.push_back(std::move(o));
            return true;
        }
    };
    struct Holding {
        Lock lock;
        Span at;
        const Local* by = nullptr;  // the variable with its `Held`, whose end gives it back
        std::size_t depth = 0;      // how many blocks are around that
    };
    // What a call of a function does, for its callers.
    struct Locking {
        std::vector<Taken> takes;
        Orders orders;
        std::vector<Lock> puts;        // `Global`s it gives back that its caller took
        std::vector<Holding> leaves;   // `Global`s that are still held after it
        std::optional<Holding> gives;  // the lock whose `Held` it gives back
    };
    // Where the walk through a function is.
    struct At {
        std::vector<Holding> held;
        bool dead = false;  // after a `return`, or what never comes back
        std::vector<Holding> missed = {};  // what a check against `none` says wasn't taken on this way
    };

    void find_cycles() {
        std::unordered_map<const Item*, std::vector<const Item*>> callers, calls;
        std::unordered_set<const Item*> reach;
        std::vector<const Item*> work;
        for (const CallOf& c : calls_) {
            callers[c.to].push_back(c.from);
            calls[c.from].push_back(c.to);
            if (what_of(c.to) != Does::nothing && reach.insert(c.to).second) work.push_back(c.to);
        }
        while (!work.empty()) {
            const Item* f = work.back();
            work.pop_back();
            for (const Item* g : callers[f]) {
                if (reach.insert(g).second) work.push_back(g);
            }
        }
        // Each after what it calls. Where functions call each other one has to come first, so then all are
        // gone through again, with what the first time found.
        std::unordered_set<const Item*> seen, active;
        std::vector<const Item*> order;
        bool round = false;
        std::function<void(const Item*)> visit = [&](const Item* f) {
            if (!reach.count(f) || !f->body || !is_ours(f) || what_of(f) != Does::nothing) return;
            if (!seen.insert(f).second) {
                round = round || active.count(f);
                return;
            }
            active.insert(f);
            for (const Item* g : calls[f]) visit(g);
            active.erase(f);
            order.push_back(f);
        };
        for (const Item* f : prog_.fns) visit(f);
        // In particular, a recursive call may swap two arguments and return early. Until
        // we have its summary the other branch alone can look like a fixed lock order. A third time
        // would swap them back, which such a function never does.
        if (round) {
            for (const Item* f : order) lock_fn(f, false);
        }
        for (const Item* f : order) lock_fn(f, true);
        cycles(globals_.all, false);
        cycles(fields_.all, true);
    }

    enum class Does { nothing, take, try_take, share, put_global, take_global };
    Does what_of(const Item* f) const {
        if (f->isolate == 9) return Does::put_global;
        if (f->isolate == 10) return Does::take_global;
        if (!f->impl_type || !f->module || f->module->name.parts.size() != 2 || names_.text(f->module->name.parts[0]) != "std" ||
            names_.text(f->module->name.parts[1]) != "sync" || f->impl_type->name != "Lock") return Does::nothing;
        std::string_view n = names_.text(f->name);
        return n == "take" || n == "take_brief" ? Does::take : n == "try_take" ? Does::try_take : n == "share" ? Does::share : Does::nothing;
    }

    void lock_fn(const Item* f, bool report) {
        report_orders_ = report;
        fn_ = f;
        now_ = {};
        ways_.clear();
        outs_.clear();
        depth_ = 0;
        made_ = {};
        ended_ = false;
        for (const Param& p : f->params) {
            if (p.mode != ParamMode::own || !p.local) continue;
            const Type* t = p.local->type;
            if (!t || t->name != "Held" || !t->item || !t->item->module) continue;
            const auto& path = t->item->module->name.parts;
            if (path.size() != 2 || names_.text(path[0]) != "std" || names_.text(path[1]) != "sync") continue;
            Lock l = numbered({0, nullptr, p.local, {}, {}, std::string(names_.text(p.name)), ""});
            now_.held.push_back({l, p.span, p.local});
        }
        std::optional<Holding> last = lock_block(f->body);
        if (!now_.dead && (!f->body->tail || f->body->tail->kind != ExprKind::none_lit)) lock_end(last);
        std::vector<Order> kept;
        std::multimap<std::pair<std::size_t, std::size_t>, const Order*> by_locks;
        for (const Order& o : made_.orders.all) by_locks.insert({o.locks(), &o});
        for (const Order& o : made_.orders.all) {
            auto [first, last] = by_locks.equal_range({o.taken.id, o.held.id});
            bool other = std::any_of(first, last, [&](const auto& x) { return !one_way(o.ways, x.second->ways); });
            // Two of different values that are taken in either order, as an `if` says, are most likely put in
            // the same order that way whichever is given first, such as by a number each has.
            if (report && (!other || (o.held.root && o.held.root == o.taken.root))) add_by_field(o);
            if (!other) kept.push_back(o);
        }
        if (report) cycles(kept, false);
        made_.orders = {};
        for (Order& o : kept) {
            o.ways.clear();
            made_.orders.add(std::move(o));
        }
        std::vector<Taken> takes = std::move(made_.takes);
        made_.takes.clear();
        for (Taken& t : takes) {
            t.ways.clear();
            add_taken(std::move(t));
        }
        locking_[f] = std::move(made_);
    }

    // Intersect successful exits only. A caller that unwraps the result cannot get here
    // from a failed `try`, an explicit `fail` or a `return none`.
    void lock_end(const std::optional<Holding>& value) {
        std::vector<Holding> kept;
        for (const Holding& h : now_.held) {
            if (h.lock.global) kept.push_back(h);
        }
        if (!ended_) {
            made_.leaves = std::move(kept);
            made_.gives = value;
            missed_ = now_.missed;
        } else {
            At all = meet({made_.leaves, false, missed_}, {std::move(kept), false, now_.missed});
            made_.leaves = std::move(all.held);
            missed_ = std::move(all.missed);
            if (!value || !made_.gives || !(value->lock == made_.gives->lock)) made_.gives.reset();
        }
        ended_ = true;
    }

    static std::vector<Holding> both(const std::vector<Holding>& a, const std::vector<Holding>& b) {
        std::vector<Holding> out;
        for (const Holding& h : a) {
            if (std::any_of(b.begin(), b.end(), [&](const Holding& x) { return x.lock == h.lock && x.by == h.by; })) out.push_back(h);
        }
        return out;
    }
    // After two ways that meet again: what's held whichever was gone, and what's held after the one if
    // it was taken at all, as the other is only gone when it wasn't.
    static At meet(const At& a, const At& b) {
        if (a.dead || b.dead) return a.dead ? b : a;
        At all{both(a.held, b.held), false, both(a.missed, b.missed)};
        for (const Holding& h : both(a.held, b.missed)) all.held.push_back(h);
        for (const Holding& h : both(b.held, a.missed)) all.held.push_back(h);
        return all;
    }

    void let_go(const Lock& l) {
        now_.held.erase(std::remove_if(now_.held.begin(), now_.held.end(), [&](const Holding& h) { return h.lock == l; }), now_.held.end());
    }

    std::optional<Holding> lock_block(const Block* b, bool success = false) {
        depth_++;
        for (const Stmt* s : b->stmts) lock_stmt(s);
        std::optional<Holding> value = b->tail ? lock_expr(b->tail, success) : std::nullopt;
        lock_drops(b->drops);
        for (std::vector<Holding>* all : {&now_.held, &now_.missed}) {
            all->erase(std::remove_if(all->begin(), all->end(), [&](const Holding& h) { return h.by && h.depth >= depth_; }), all->end());
        }
        depth_--;
        return value;
    }

    // A `break`, or a `return` in a closure: what's held then may be what's held after each loop it's in.
    void lock_out() {
        for (At& o : outs_) o = meet(o, now_);
        now_.dead = true;
    }

    // Goes through what may run any number of times, or not at all.
    template <class F>
    void lock_maybe(F&& run) {
        At before = now_;
        std::size_t ways = ways_.size();
        outs_.push_back({{}, true});
        run();
        ways_.resize(ways);
        now_ = meet(meet(before, now_), outs_.back());
        outs_.pop_back();
    }

    // The variable a pattern gives what it matches, past `some(...)`.
    static const Local* bound(const Pattern* p) {
        while (p && p->kind == PatternKind::variant && p->elems.size() == 1) p = p->elems[0];
        return p && p->kind == PatternKind::binding ? p->local : nullptr;
    }

    void keep(const std::optional<Holding>& value, const Local* by) {
        if (!value || value->lock.global || !by || now_.dead) return;
        now_.held.push_back({value->lock, value->at, by, depth_});
    }

    void lock_stmt(const Stmt* s) {
        if (now_.dead || s->kind == StmtKind::item) return;
        std::optional<Holding> value = s->value ? lock_expr(s->value, s->else_ || s->else_block) : std::nullopt;
        lock_drops(s->drops);
        if (s->kind == StmtKind::let) {
            if (s->else_ || s->else_block) {
                At had = now_;
                if (value) let_go(value->lock);
                if (s->else_) lock_expr(s->else_);
                if (s->else_block) lock_block(s->else_block);
                now_ = had;
            }
            const Local* l = s->local ? s->local : bound(s->pattern);
            if (s->local && !s->is_var) first_[s->local] = s->value;
            if (value && value->lock.global && l) from_[l] = *value;
            keep(value, l);
            return;
        }
        if (s->kind == StmtKind::return_) {
            if (in_closure_) lock_out();
            else if (!now_.dead && (!s->value || s->value->kind != ExprKind::none_lit)) lock_end(value);
            now_.dead = true;
            return;
        }
        for (const Expr* x : {s->target, s->else_, s->cond, s->pool, s->step, s->zip_with, s->range_of, s->text_sep}) {
            if (x) lock_expr(x);
        }
        if (s->else_block) lock_block(s->else_block);
        if (s->kind == StmtKind::assign && s->target->kind == ExprKind::name && !s->compound) {
            lock_drop(s->target->local);
            keep(value, s->target->local);
            from_.erase(s->target->local);
            if (value && value->lock.global) from_[s->target->local] = *value;
        }
        if (s->body) {
            At before = now_;
            if (s->is_parallel) now_.held.clear();  // it's other threads that run it
            lock_maybe([&] {
                if (s->iter_next) lock_call(s->iter_next, false, s->value);
                if (s->kind == StmtKind::while_ && s->cond) lock_none(s->cond, true);
                lock_block(s->body);
                lock_drops(s->pass_drops);
            });
            if (s->is_parallel) now_ = std::move(before);
        }
        if (s->kind == StmtKind::break_ || s->kind == StmtKind::continue_) lock_out();
        if (s->kind == StmtKind::fail) {
            if (in_closure_) lock_out();
            now_.dead = true;
        }
    }

    // Lets go of the locks that weren't taken where `cond` is `is`: those whose `Held?` it says is `none`.
    void lock_none(const Expr* cond, bool is) {
        if (cond->kind == ExprKind::unary && cond->op == Op::log_not) return lock_none(cond->lhs, !is);
        if (cond->kind != ExprKind::binary) return;
        if (cond->op == (is ? Op::log_and : Op::log_or)) {
            lock_none(cond->lhs, is);
            lock_none(cond->rhs, is);
            return;
        }
        if (cond->op != (is ? Op::eq : Op::ne)) return;
        if (cond->rhs->kind == ExprKind::none_lit) lock_missed(cond->lhs);
        else if (cond->lhs->kind == ExprKind::none_lit) lock_missed(cond->rhs);
    }

    // Lets go of what would be held if `e`, which is `none` here, weren't.
    void lock_missed(const Expr* e) {
        while (e && e->kind == ExprKind::unsafe_block && e->block->stmts.empty()) e = e->block->tail;
        if (!e) return;
        const Local* by = e->kind == ExprKind::name ? e->local : nullptr;
        auto from = from_.find(by);
        auto is = [&](const Holding& h) {
            if (h.by) return h.by == by;
            // A `Global` that this thread has from elsewhere stays.
            return by ? from != from_.end() && h.lock == from->second.lock && h.at.begin == from->second.at.begin && h.at.file == from->second.at.file
                      : e->kind == ExprKind::call && h.at.begin == e->span.begin && h.at.end == e->span.end && h.at.file == e->span.file;
        };
        for (const Holding& h : now_.held) {
            if (is(h)) now_.missed.push_back(h);
        }
        now_.held.erase(std::remove_if(now_.held.begin(), now_.held.end(), is), now_.held.end());
    }

    // Goes through an expression in the order it runs, and gives the lock whose `Held` its value is.
    std::optional<Holding> lock_expr(const Expr* e, bool success = false) {
        if (now_.dead) return {};
        std::optional<Holding> value;
        switch (e->kind) {
            case ExprKind::block:
            case ExprKind::unsafe_block: value = lock_block(e->block, success); break;
            case ExprKind::unwrap:
            case ExprKind::try_: value = lock_expr(e->lhs, true); break;
            case ExprKind::name:
            case ExprKind::self:
                if (!e->moves || !e->local) break;
                for (std::size_t i = 0; i < now_.held.size(); i++) {
                    if (now_.held[i].by != e->local) continue;
                    value = now_.held[i];
                    now_.held.erase(now_.held.begin() + static_cast<std::ptrdiff_t>(i));
                    break;
                }
                break;
            case ExprKind::closure: {
                // It's only ever given to a call, which runs it or doesn't.
                in_closure_++;
                lock_maybe([&] { lock_expr(e->parts->body); });
                in_closure_--;
                break;
            }
            case ExprKind::loop: lock_maybe([&] { lock_block(e->block); }); break;
            case ExprKind::if_: {
                std::optional<Holding> given = lock_expr(e->cond, e->parts->let_pattern != nullptr);
                At other = now_;
                std::size_t ways = ways_.size();
                ways_.push_back({e, 0});
                if (!e->parts->let_pattern) lock_none(e->cond, true);
                if (e->parts->let_pattern) {
                    depth_++;
                    keep(given, bound(e->parts->let_pattern));
                }
                lock_block(e->block);
                if (e->parts->let_pattern) {
                    lock_drops(e->parts->let_drops);
                    if (const Local* l = bound(e->parts->let_pattern)) lock_drop(l);
                    depth_--;
                }
                std::swap(now_, other);
                ways_.resize(ways);
                ways_.push_back({e, 1});
                if (!e->parts->let_pattern) lock_none(e->cond, false);
                else if (!given) lock_missed(e->cond);
                if (given) let_go(given->lock);
                if (e->parts->else_) lock_expr(e->parts->else_);
                ways_.resize(ways);
                // What's after a way that doesn't come back is on the other one.
                if (now_.dead != other.dead) ways_.push_back({e, now_.dead ? 0 : 1});
                now_ = meet(now_, other);
                break;
            }
            case ExprKind::match: {
                std::optional<Holding> given = lock_expr(e->parts->scrutinee);
                At before = now_;
                At all;
                all.dead = true;
                std::size_t ways = ways_.size();
                std::uint32_t arm = 0, surviving = 0, live = 0;
                bool some = false;  // whether an arm before has every value that isn't `none`
                for (const MatchArm& a : e->parts->arms) {
                    now_ = before;
                    ways_.resize(ways);
                    ways_.push_back({e, arm++});
                    const Local* l = bound(a.pattern);
                    // Only `some(...)` has it.
                    if (given && (!a.pattern || a.pattern->kind != PatternKind::variant || a.pattern->elems.empty())) let_go(given->lock);
                    if (!given && a.pattern && (a.pattern->kind == PatternKind::none || (some && a.pattern->kind == PatternKind::wildcard)))
                        lock_missed(e->parts->scrutinee);
                    some = some || (l && !a.guard && a.pattern->kind == PatternKind::variant);
                    depth_++;
                    keep(given, l);
                    if (a.guard) lock_expr(a.guard);
                    if (a.body) lock_expr(a.body);
                    lock_drops(a.drops);
                    if (!now_.dead) {
                        surviving = arm - 1;
                        live++;
                    }
                    if (l) lock_drop(l);
                    depth_--;
                    all = meet(all, now_);
                }
                ways_.resize(ways);
                if (live == 1) ways_.push_back({e, surviving});
                now_ = e->parts->arms.empty() ? before : all;
                break;
            }
            case ExprKind::binary:
                value = lock_expr(e->lhs);
                if (e->op == Op::coalesce || e->op == Op::log_and || e->op == Op::log_or) {
                    At before = now_;
                    if (value) let_go(value->lock);
                    if (e->op != Op::coalesce) lock_none(e->lhs, e->op == Op::log_and);
                    lock_expr(e->rhs);
                    now_ = e->op == Op::coalesce ? before : meet(before, now_);
                } else {
                    value.reset();
                    lock_expr(e->rhs);
                }
                break;
            case ExprKind::call: value = lock_call(e, success); break;
            default: each_child(const_cast<Expr*>(e), [&](Expr* x) { lock_expr(x); }, [&](Block* b) { lock_block(b); }); break;
        }
        if (e->type && e->type->kind == TypeKind::never) now_.dead = true;
        return value;
    }

    void lock_drop(const Local* l) {
        now_.held.erase(std::remove_if(now_.held.begin(), now_.held.end(), [&](const Holding& h) { return h.by == l; }), now_.held.end());
    }

    // Use the ownership pass's drop order, including early exits. A guard can put back
    // a Global or acquire another lock before the preceding local gives up its Held.
    void lock_drops(const Slice<Local*>& locals) {
        if (now_.dead) return;
        for (const Local* l : locals) {
            lock_drop(l);
            const Item* drop = drop_of(l);
            if (!drop || !locking_.count(drop)) continue;
            auto resolve = [&](const Lock& lock) -> std::optional<Lock> {
                if (lock.global) return lock;
                if (drop->params.empty() || drop->params[0].local != lock.root || l->reassigned) return {};
                auto init = first_.find(l);
                if (init != first_.end() && !l->mutated) {
                    if (auto from = lock_at(init->second, lock.fields, lock.steps)) return from;
                }
                return numbered({0, nullptr, l, lock.fields, lock.field, std::string(names_.text(l->name)), lock.steps});
            };
            apply_locks(locking_.at(drop), l->span, false, true, resolve);
        }
    }

    std::optional<Holding> lock_call(const Expr* e, bool success, const Expr* iterator = nullptr) {
        const Item* f = e->item;
        Does does = f && (e->call == CallKind::fn || e->call == CallKind::method) ? what_of(f) : Does::nothing;
        if (e->call == CallKind::some && e->args.size() == 1) return lock_expr(e->args[0].value);
        if (e->call == CallKind::context) {
            std::optional<Holding> value = lock_expr(e->callee->lhs, success);
            lock_maybe([&] {  // the text is only worked out for an error
                for (const Arg& a : e->args) lock_expr(a.value);
            });
            return value;
        }
        std::vector<std::pair<const Expr*, Holding>> moved;
        auto argument = [&](const Expr* x) {
            if (auto h = lock_expr(x); h && !h->lock.global) moved.emplace_back(x, *h);
        };
        if (!iterator && e->callee && e->callee->lhs && e->call != CallKind::fn) argument(e->callee->lhs);
        for (const Arg& a : e->args) argument(a.value);
        if (e->parts->trailing) lock_expr(e->parts->trailing);
        if (now_.dead) return {};
        switch (does) {
            case Does::share: return {};
            case Does::take:
            case Does::try_take: {
                std::optional<Lock> l = lock_at(e->callee->lhs);
                if (!l) return {};
                if (does == Does::take) lock_taken({*l, e->span, e->span, ways_});
                return Holding{*l, e->span};
            }
            case Does::take_global: {
                Lock l = global(f);
                // A thread that has it already gets none, without a wait.
                if (std::any_of(now_.held.begin(), now_.held.end(), [&](const Holding& h) { return h.lock == l; })) return {};
                lock_taken({l, e->span, e->span, ways_});
                now_.held.push_back({l, e->span});
                return now_.held.back();
            }
            case Does::put_global: {
                Lock l = global(f);
                std::size_t n = now_.held.size();
                let_go(l);
                if (now_.held.size() == n) made_.puts.push_back(l);
                return {};
            }
            case Does::nothing: break;
        }
        auto it = f ? locking_.find(f) : locking_.end();
        if (it == locking_.end()) return {};
        bool spawns = e->bmethod == BMethod::thread_spawn;  // another thread does it, which holds nothing yet
        auto resolve = [&](const Lock& l) -> std::optional<Lock> {
            if (l.global) return l;
            for (std::size_t i = 0; i < f->params.size(); i++) {
                if (f->params[i].local != l.root) continue;
                const Expr* x = spawns ? e->args[0].value : iterator && i == 0 ? iterator
                                        : i < e->ordered_args.size() ? e->ordered_args[i] : nullptr;
                for (const auto& [arg, h] : moved) {
                    if (arg == x) return h.lock;
                }
                std::optional<Lock> out = x ? lock_at(x, l.fields, l.steps) : std::nullopt;
                if (out && l.field.first) out->field = l.field;
                return out;
            }
            return {};
        };
        bool may_fail = e->type && (e->type->kind == TypeKind::optional || e->type->is_result);
        return apply_locks(it->second, e->span, spawns, success || !may_fail, resolve);
    }

    template <class Resolve>
    std::optional<Holding> apply_locks(const Locking& in, Span at, bool spawns, bool success, Resolve resolve) {
        for (const Taken& t : in.takes) {
            if (spawns) break;
            if (std::optional<Lock> l = resolve(t.lock)) lock_taken({*l, t.at, at, ways_});
        }
        for (const Order& o : in.orders.all) {
            std::optional<Lock> a = resolve(o.held), b = resolve(o.taken);
            if (a && b && !(*a == *b)) add_order({*a, *b, o.held_at, o.taken_at, o.by, o.fn, ways_, at, fn_});
        }
        if (spawns) return {};
        for (const Lock& l : in.puts) {
            std::size_t n = now_.held.size();
            let_go(l);
            if (now_.held.size() == n) made_.puts.push_back(l);
        }
        if (!success) return {};
        for (const Holding& h : in.leaves) now_.held.push_back(h);
        if (!in.gives) return {};
        std::optional<Lock> l = resolve(in.gives->lock);
        return l ? std::optional<Holding>(Holding{*l, in.gives->at}) : std::nullopt;
    }

    void lock_taken(Taken t) {
        for (const Holding& h : now_.held) {
            if (!(h.lock == t.lock)) add_order({h.lock, t.lock, h.at, t.at, t.by, fn_, t.ways});
        }
        add_taken(std::move(t));
    }

    void add_taken(Taken t) {
        if (t.lock.global) t.ways.clear();
        bool has = std::any_of(made_.takes.begin(), made_.takes.end(), [&](const Taken& x) { return x.lock == t.lock && x.ways == t.ways; });
        if (has) return;
        if (made_.takes.size() < kMostOrders) made_.takes.push_back(std::move(t));
        else lock_limit(t.by);
    }

    static constexpr std::size_t kProgramOrders = 4096;
    static constexpr std::size_t kLongest = 16;

    void lock_limit(Span at, const Item* owner = nullptr) {
        if (limited_ || !report_orders_) return;
        limited_ = true;
        add(at, "lock-limit", "static", fn_name(owner ? owner : fn_), "lock order analysis reached its limit; some cycles may be missing",
            {{"per_function", std::to_string(kMostOrders)}, {"per_graph", std::to_string(kProgramOrders)},
             {"length", std::to_string(kLongest)}});
    }

    // Two `Global`s are the same ones in every function.
    void add_order(Order o) {
        if (o.held.global && o.taken.global) {
            o.ways.clear();
            Span at = o.by;
            if (report_orders_ && !globals_.add(std::move(o), kProgramOrders)) lock_limit(at);
        } else {
            Span at = o.by;
            if (!made_.orders.add(std::move(o))) lock_limit(at);
        }
    }

    // Two fields of a type are the same ones in every function that's given the same value of it.
    void add_by_field(Order o) {
        if (!o.held.field.first || !o.taken.field.first || o.held.field == o.taken.field) return;
        for (Lock* l : {&o.held, &o.taken}) {
            const Type* t = l->field.first;
            l->global = t;
            l->root = nullptr;
            l->fields = {l->field.second};
            l->name = std::string(t->name) + "." + std::string(names_.text(t->item->fields[l->field.second].name));
            l->steps.clear();
            *l = numbered(std::move(*l));
        }
        o.ways.clear();
        Span at = o.by;
        if (!fields_.add(std::move(o), kProgramOrders)) lock_limit(at);
    }

    Lock numbered(Lock l) {
        l.id = lock_ids_.emplace(std::tuple(l.global, l.root, l.fields), lock_ids_.size() + 1).first->second;
        return l;
    }

    Lock global(const Item* f) {
        std::string n(f->impl_type->name);
        return numbered({0, f->impl_type, nullptr, {}, {}, n, ""});
    }

    // Which lock is at a place, `fields` further on, which are written as `after`.
    // It's named by the variable it was made for, not by others it was given to.
    std::optional<Lock> lock_at(const Expr* e, std::vector<std::uint32_t> fields = {}, std::string after = "") {
        std::pair<const Type*, std::uint32_t> field{};
        auto step_in = [&] {
            fields.erase(fields.begin());
            after.erase(0, std::min(after.find('.', 1), after.size()));
        };
        for (std::uint32_t steps = 0; e && steps < 64; steps++) {
            switch (e->kind) {
                case ExprKind::name:
                case ExprKind::self: {
                    const Local* l = e->local;
                    if (!l || l->reassigned) return {};
                    auto it = first_.find(l);
                    if (it != first_.end() && !l->mutated) {
                        if (std::optional<Lock> from = lock_at(it->second, fields, after)) {
                            if (field.first) from->field = field;
                            return from;
                        }
                    }
                    return numbered({0, nullptr, l, std::move(fields), field, std::string(l->name ? names_.text(l->name) : "self"), after});
                }
                case ExprKind::field: {
                    const Type* t = e->lhs->type;
                    std::string n = t->kind == TypeKind::tuple ? std::to_string(e->field_index) : std::string(names_.text(e->member));
                    if (!field.first && fields.empty() && t->kind == TypeKind::struct_) field = {t, e->field_index};
                    after = "." + n + after;
                    fields.insert(fields.begin(), e->field_index);
                    e = e->lhs;
                    break;
                }
                case ExprKind::index:
                    if (!e->box_value) return {};
                    fields.insert(fields.begin(), kBoxed);
                    after = ".value" + after;
                    e = e->lhs;
                    break;
                case ExprKind::unsafe_block:
                case ExprKind::block:
                    if (!e->block->stmts.empty()) return {};
                    e = e->block->tail;
                    break;
                case ExprKind::struct_lit:
                case ExprKind::tuple:
                    if (fields.empty() || fields[0] >= e->parts->elems.size()) return {};
                    e = e->parts->elems[fields[0]];
                    step_in();
                    break;
                case ExprKind::array_lit:  // `Box(x)`, and `Shared(x)`
                    if (!is_box(e->type) || fields.empty() || fields[0] != kBoxed || e->parts->elems.size() != 1) return {};
                    e = e->parts->elems[0];
                    step_in();
                    break;
                case ExprKind::call: {
                    bool same = (e->item && e->call == CallKind::method && what_of(e->item) == Does::share) ||
                                (e->bmethod == BMethod::copy && e->type && e->type->kind == TypeKind::list && e->type->shared);
                    if (!same) return {};
                    e = e->callee->lhs;
                    break;
                }
                default: return {};
            }
        }
        return {};
    }

    static bool one_way(const Ways& a, const Ways& b) {
        for (const auto& x : a) {
            for (const auto& y : b) {
                if (x.first == y.first && x.second != y.second) return false;
            }
        }
        return true;
    }

    // Reports each set of locks that `orders` go round in a cycle, the shortest way first.
    void cycles(const std::vector<Order>& orders, bool guess) {
        std::unordered_map<std::size_t, std::vector<std::size_t>> after;  // by the lock that's held
        for (std::size_t i = 0; i < orders.size(); i++) after[orders[i].held.id].push_back(i);
        std::set<std::set<std::size_t>> told;
        for (std::size_t first = 0; first < orders.size(); first++) {
            // From what it takes back to what it holds, a step longer each time.
            std::vector<std::vector<std::size_t>> ways{{first}};
            std::set<std::size_t> been{orders[first].taken.id};
            for (std::size_t at = 0; at < ways.size(); at++) {
                std::vector<std::size_t> way = ways[at];
                if (way.size() == kLongest) {
                    if (after.count(orders[way.back()].taken.id)) lock_limit(orders[first].by, orders[first].fn);
                    continue;
                }
                bool found = false;
                for (std::size_t k : after[orders[way.back()].taken.id]) {
                    if (!std::all_of(way.begin(), way.end(), [&](std::size_t i) { return one_way(orders[i].ways, orders[k].ways); })) continue;
                    if (orders[k].taken == orders[first].held) {
                        way.push_back(k);
                        std::set<std::size_t> round;
                        for (std::size_t i : way) round.insert(orders[i].taken.id);
                        if (told.insert(std::move(round)).second) say_cycle(orders, way, guess);
                        found = true;
                        break;
                    }
                    if (been.insert(orders[k].taken.id).second) {
                        ways.push_back(way);
                        ways.back().push_back(k);
                    }
                }
                if (found) break;
            }
        }
    }

    // A place, in text with its file's name alone, as the messages of a debug build have it.
    std::string place(Span at, bool whole = true) const {
        auto [line, col] = sources_.file(at.file).position(at.begin);
        const std::string& path = sources_.file(at.file).path;
        return (whole ? path : fs::path(path).filename().generic_string()) + ":" + std::to_string(line) + ":" + std::to_string(col);
    }

    void say_cycle(const std::vector<Order>& orders, std::vector<std::size_t> way, bool guess) {
        // The same cycle is found again in each caller, and by the types its locks are fields of. One that a
        // function has only by how it's called has that function's places for each step, so it's the calls
        // that tell it from another.
        std::set<std::string> places, calls;
        std::set<std::pair<const Type*, std::uint32_t>> fields;
        for (std::size_t i : way) {
            const Order& o = orders[i];
            places.insert(place(o.taken_at) + " " + place(o.held_at) + " " + place(o.by));
            if (o.call.file) calls.insert(place(o.call));
            fields.insert(o.taken.field);
        }
        bool by_calls = places.size() < way.size() && calls.size() > 1;
        if (guess && cycles_by_field_.count(fields)) return;
        if (!fields.count({})) cycles_by_field_.insert(std::move(fields));
        bool told = !cycles_.insert(places).second;
        if (by_calls) places.insert(calls.begin(), calls.end()), told = !cycles_.insert(std::move(places)).second;
        if (told) return;
        // It's told of at the last place, where the one that's wrong most likely is.
        auto where = [&](const Order& o) { return by_calls && o.call.file ? o.call : o.by; };
        auto last = std::max_element(way.begin(), way.end(), [&](std::size_t a, std::size_t b) {
            Span x = where(orders[a]), y = where(orders[b]);
            return std::pair(x.file, x.begin) < std::pair(y.file, y.begin);
        });
        std::rotate(way.begin(), last, way.end());
        const Order& o = orders[way[0]];
        std::string message, steps;
        for (std::size_t i = 0; i < way.size(); i++) {
            const Order& x = orders[way[i]];
            std::string taken = x.taken.name + x.taken.steps, held = x.held.name + x.held.steps;
            if (i) message += i == 1 ? ", but " : ", and ";
            Span from = where(x);
            bool here = from.file == x.taken_at.file && from.begin == x.taken_at.begin;
            if (here) {
                message += "`" + taken + "` is taken " + (i ? "at " + place(x.taken_at, false) : "here");
            } else {
                message += (i ? "the call at " + place(from, false) : "this call") + " takes `" + taken + "`, at " + place(x.taken_at, false) + ",";
            }
            message += " with `" + held + "` held since " + place(x.held_at, false);
            steps += std::string(i ? "," : "") + "{\"takes\":" + json_text(taken) + ",\"at\":" + json_text(place(x.taken_at)) +
                     ",\"holds\":" + json_text(held) + ",\"since\":" + json_text(place(x.held_at)) +
                     (here ? "" : ",\"call\":" + json_text(place(from))) + "}";
        }
        message += guess ? ": threads with the same ones could wait for each other for ever" : ": two threads could wait for each other for ever";
        add(where(o), "lock-order", guess ? "guess" : "static", fn_name(by_calls && o.call.file ? o.caller : o.fn), std::move(message),
            {{"cycle", "[" + steps + "]"}});
    }

    // --- the C -------------------------------------------------------------------------------

    // The functions that run on each pass of a loop: what's called in one, and what that calls.
    void find_looped() {
        std::unordered_map<const Item*, std::vector<const Item*>> calls;
        std::vector<const Item*> work;
        auto take = [&](const Item* f) {
            if (looped_.insert(f).second) work.push_back(f);
        };
        for (const CallOf& c : calls_) {
            calls[c.from].push_back(c.to);
            if (c.in_loop) take(c.to);
        }
        while (!work.empty()) {
            const Item* f = work.back();
            work.pop_back();
            for (const Item* g : calls[f]) take(g);
        }
    }

    std::string in_looped(const Item* fn) const {
        while (fn->is_closure && fn->closure_in) fn = fn->closure_in;
        return looped_.count(fn) ? ", in a function a loop calls" : "";
    }

    // The C of the program's own functions and of all they call.
    void read_c() {
        std::vector<Item*> roots;
        for (Item* f : prog_.fns) {
            if (f->body && !f->is_closure && is_ours(f)) roots.push_back(f);
        }
        Lowered c = lower(prog_, sources_, names_, EmitOptions{}, roots);
        find_allocators(c);
        for (const Lowered::Fn& f : c.fns) {
            if (is_ours(f.item) && !is_debug_only(f.item->c_name)) read_fn(f);
        }
    }

    // Which functions in the C may take memory, themselves or by what they call, but for what's only on
    // the way to a panic. A call through a function's address isn't followed.
    void find_allocators(const Lowered& c) {
        std::unordered_map<std::string, std::vector<std::string>> callers;
        std::vector<std::string> work;
        auto take = [&](const std::string& f) {
            if (is_debug_only(f)) return;
            if (may_.insert(f).second) work.push_back(f);
        };
        for (const Item* f : c.c_fns) {
            if (allocates(f->link_name.empty() ? names_.text(f->name) : f->link_name)) take(std::string(f->c_name));
        }
        auto read = [&](std::string_view text) {
            find_templates(text, take);
            for (const CFn& f : functions(text)) {
                std::string name(f.name);
                for (std::string& called : c_calls(text.substr(f.at, f.end - f.at))) {
                    if (allocates(called)) take(name);
                    else callers[std::move(called)].push_back(name);
                }
            }
        };
        for (const Lowered::Fn& f : c.fns) read(f.text);
        read(c.glue);
        while (!work.empty()) {
            std::string f = std::move(work.back());
            work.pop_back();
            for (const std::string& g : callers[f]) take(g);
        }
    }

    // The functions the runtime's templates make: `#define CX_HEAP_NAME x`, then `#include "calx_heap.h"`.
    template <class Take>
    static void find_templates(std::string_view text, Take&& take) {
        std::string name;
        for (std::size_t at = 0; at < text.size();) {
            std::size_t e = std::min(text.find('\n', at), text.size());
            std::string_view l = text.substr(at, e - at);
            at = e + 1;
            if (starts(l, "#define ")) {
                std::size_t n = l.find("_NAME ");
                if (n != std::string_view::npos && l.find(' ', 8) == n + 5) name = l.substr(n + 6);
            } else if (starts(l, "#include \"") && !name.empty()) {
                std::string_view file = l.substr(10, l.rfind('"') - 10);
                for (const TemplateRow& r : template_rows()) {
                    if (r.file == file && r.does.find('a') != std::string_view::npos) take(name + std::string(r.ends));
                }
                name.clear();
            }
        }
    }

    // The Calx function a C function is, or whose `parallel for` body it is.
    const Item* item_of(std::string_view name) const {
        if (starts(name, "cx_par_")) {
            name.remove_prefix(7);
            std::size_t e = name.rfind('_');
            if (e != std::string_view::npos) name = name.substr(0, e);
        }
        auto it = items_.find(name);
        return it == items_.end() ? nullptr : it->second;
    }

    void read_fn(const Lowered::Fn& f) {
        std::unordered_map<const Expr*, std::vector<std::string>> takes;  // what each one's own C calls that takes memory
        for (const auto& [name, spots] : f.spots) {
            bool whole = name == "(copy)" || name == "(copy64)";
            if (!whole && !allocates(name) && !may_.count(name)) continue;
            for (const Lowered::Spot& s : spots) {
                // The list is on the stack, and has only views of the text.
                if (name == "cx_text_split_into" && s.expr && parts_are_views(s.expr)) continue;
                if (whole) {
                    Span at = s.expr ? s.expr->span : s.local ? s.local->span : s.stmt ? s.stmt->span : Span{};
                    auto it = around_.find(s.expr);
                    copied(f.item, s.copied, at, it == around_.end() ? loops_at(at) : it->second.loops);
                } else if (s.expr) {
                    takes[s.expr].push_back(name);
                } else if (s.stmt) {
                    tell(f.item, s.stmt->value ? s.stmt->value->span : s.stmt->span, nullptr, {name});
                }
            }
        }
        // A call in the C is said of the innermost expression that has it, so one that makes the same
        // call for itself isn't told of when a part of it does.
        std::vector<const Expr*> inner;
        for (const auto& [e, names] : takes) inner.push_back(e);
        for (const Expr* e : inner) {
            for (auto it = around_.find(e); it != around_.end() && it->second.up; it = around_.find(it->second.up)) {
                const Expr* up = it->second.up;
                if (!takes.count(up) && makes(up)) takes[up];
                if (up->item && !up->item->is_extern && may_.count(std::string(up->item->c_name)) && !takes.count(up)) {
                    takes[up].push_back(std::string(up->item->c_name));
                }
            }
        }
        for (const auto& [e, names] : takes) tell(f.item, e->span, e, names);
    }

    // Whether an expression makes a value that has memory of its own, whatever its parts do.
    bool makes(const Expr* e) const {
        switch (e->kind) {
            case ExprKind::string_lit: {
                if (e->parts->interpolations.empty() || e->print_into) return false;
                auto it = around_.find(e);
                const Expr* up = it == around_.end() ? nullptr : it->second.up;
                return !(up && up->kind == ExprKind::call && up->call == CallKind::builtin);  // printed, or a panic's
            }
            case ExprKind::array_lit:
                return e->type && e->type->kind == TypeKind::list && !e->stays && !on_stack_.count(e) && (!e->parts->elems.empty() || e->parts->repeat);
            case ExprKind::call:
                switch (e->bmethod) {
                    case BMethod::to_list: case BMethod::to_bytes: case BMethod::list_map: case BMethod::to_lower_root: case BMethod::to_upper_root:
                    case BMethod::text_replace: case BMethod::repeat: case BMethod::pad_start: case BMethod::pad_end: case BMethod::join:
                    case BMethod::queue_send: case BMethod::thread_spawn: return true;
                    default: return false;
                }
            default: return false;
        }
    }

    static bool is_box(const Type* t) { return t && t->kind == TypeKind::list && (t->boxed || t->shared); }

    void tell(const Item* fn, Span at, const Expr* e, const std::vector<std::string>& names) {
        auto say = [&](const char* kind, std::string message, bool asked = false) {
            auto it = around_.find(e);
            std::size_t loops = it == around_.end() ? loops_at(at) : it->second.loops;
            message += loops ? ", on each pass of a loop" : in_looped(fn);
            std::vector<std::pair<const char*, std::string>> values = {{"loops", std::to_string(loops)}};
            if (asked) values.push_back({"asked", "true"});
            add(at, kind, "static", fn_name(fn), std::move(message), std::move(values));
        };
        bool itself = names.empty();
        std::string_view copies;       // the type a copy the compiler wrote is of
        bool text = false;             // a `str` copied into a `String`
        for (const std::string& name : names) {
            if (const Item* callee = item_of(name)) {
                // What the program's own functions do is told of there.
                if (!is_ours(callee)) say("allocation", "`" + full_name(callee) + "` may take memory");
                continue;
            }
            itself = true;
            std::string_view n = runtime_name(name);
            if (starts(n, "cx_copy_")) copies = n.substr(8);
            text = text || n == "cx_string_from" || n == "cx_string_owned" || n == "cx_string_part_of";
        }
        if (!itself) return;
        if (e && e->parts->to_dyn && !makes(e)) return say("allocation", "takes memory for a value of its own");
        const Type* on = e && e->callee && e->callee->lhs ? e->callee->lhs->type : nullptr;
        switch (e ? e->kind : ExprKind::name) {
            case ExprKind::slice:
                if (e->type->kind == TypeKind::list) return say("copy", "a part of a list is a copy, in memory of its own; to only look at it, go over its indexes");
                return say("copy", "a part of text that's kept is a copy, in memory of its own");
            case ExprKind::string_lit:
                if (!e->parts->interpolations.empty()) return say("allocation", "puts text together");
                break;
            case ExprKind::array_lit: return say("allocation", is_box(e->type) ? "takes memory for a value of its own" : "makes a list");  // a `Box` of one value
            case ExprKind::call:
                switch (e->bmethod) {
                    case BMethod::copy:
                    case BMethod::to_list: return say("allocation", text ? "copies text, as asked" : "copies it, as asked", true);
                    case BMethod::to_bytes: return say("copy", "copies the text's bytes into a list");
                    case BMethod::push_str: return say("allocation", "takes more memory as it grows; `reserve` room first where the length is known");
                    case BMethod::push: case BMethod::push_first: case BMethod::push_last: case BMethod::insert: case BMethod::extend: case BMethod::reserve:
                    case BMethod::insert_first: case BMethod::insert_last: case BMethod::compute_if_absent:
                        if (on && on->kind == TypeKind::string) return say("allocation", "takes more memory as it grows; `reserve` room first where the length is known");
                        if (on && (on->kind == TypeKind::list || on->kind == TypeKind::deque))
                            return say("allocation", "takes more memory as it grows; `reserve` room first where the number is known");
                        return say("allocation", "takes more memory as it grows");
                    case BMethod::list_map: case BMethod::list_filter: return say("allocation", "makes a list");
                    case BMethod::sort: case BMethod::sort_by: case BMethod::sort_by_key: return say("allocation", "may take memory to sort in");
                    case BMethod::queue_send: return say("allocation", "a message sent waits in memory of the queue's, which may grow");
                    case BMethod::thread_spawn: return say("allocation", "starts a thread, with memory for what it's given");
                    case BMethod::to_lower_root: case BMethod::to_upper_root: case BMethod::text_replace: case BMethod::repeat: case BMethod::pad_start:
                    case BMethod::pad_end: case BMethod::join: case BMethod::split: case BMethod::split_once: case BMethod::split_whitespace:
                    case BMethod::lines: return say("allocation", "makes new text, or a list of its parts");
                    default: break;
                }
                if (e->call == CallKind::construct && e->type->kind == TypeKind::receiver) return say("allocation", "makes a queue");
                if (e->call == CallKind::builtin) return say("allocation", "takes more memory as it grows");
                break;
            default: break;
        }
        if (text) return say("copy", "a `str` that's kept becomes a `String`, which copies it");
        if (!copies.empty()) return say("copy", "copies a whole `" + std::string(copies) + "`, with memory of its own");
        say("allocation", "takes memory");
    }

    std::size_t loops_at(Span at) const {
        std::uint32_t line = line_of(at);
        std::size_t n = 0;
        for (auto it = loops_.lower_bound({at.file, 0}); it != loops_.end() && it->first.first == at.file; ++it) {
            const Loop& l = it->second;
            if ((line > l.first && line <= l.last) || (line == l.first && l.first == l.last)) n++;
        }
        return n;
    }

    // --- clang -------------------------------------------------------------------------------

    // Compiles each file with a function of the program's own as a release build does, but for
    // ThinLTO, whose optimizer runs in the linker and records nothing here. Each of those functions
    // is kept as it stands, beside its inlined copies, or one that's only called with constants
    // would leave nothing of its loops to look at.
    bool ask_clang(std::string& why) {
        trim_analyses(tc_.cache);
        fs::path dir = fs::path(tc_.cache) / "analyze" / unique_stamp();
        std::error_code ec;
        fs::create_directories(dir, ec);
        struct Remove {
            fs::path dir;
            ~Remove() {
                std::error_code e;
                fs::remove_all(dir, e);
            }
        } remove{dir};
        std::vector<std::vector<std::string>> commands;
        std::vector<std::string> bases;
        for (std::size_t i = 0; i < files_.size(); i++) {
            std::string c;
            std::size_t done = 0;
            const std::string& text = files_[i].text;
            bool any = false;
            for (const CFn& f : functions(text)) {
                const Item* item = item_of(f.name);
                if (!item || !is_ours(item)) continue;
                any = true;
                c.append(text, done, f.at - done);
                c += "__attribute__((used)) ";
                done = f.at;
            }
            if (!any) continue;
            c.append(text, done, std::string::npos);
            std::string base = (dir / std::to_string(i)).string();
            if (!write_file_atomic(base + ".c", c)) {
                why = "can't write " + base + ".c";
                return false;
            }
            std::vector<std::string> cmd = object_command(tc_, opt_.cpu, base + ".c", base + ".o");
            // A record has its file's path without what that has in common with the folder clang was
            // started in, so clang is told it was the root.
            cmd.insert(cmd.end(), {"-fdebug-compilation-dir=/", "-fstack-usage", "-fsave-optimization-record", "-foptimization-record-file=" + base + ".yaml",
                                   "-foptimization-record-passes=loop-vectorize|slp-vectorizer"});
            commands.push_back(std::move(cmd));
            bases.push_back(std::move(base));
        }
        if (run_parallel(commands) != 0) {
            why = "clang can't compile the program's C";
            return false;
        }
        for (const std::string& base : bases) {
            std::string text;
            if (read_file(base + ".yaml", text)) {
                for (Record& r : read_records(text)) {
                    if (std::uint32_t file = file_of(r.file)) records_[file].push_back(std::move(r));
                }
            }
            if (read_file(base + ".su", text)) read_stack(text);
        }
        return true;
    }

    // The source file a record is of, or 0. clang ends a path at the first byte that isn't UTF-8, with
    // U+FFFD there, so such a path is known by what comes before it, where only one file has that.
    std::uint32_t file_of(const std::string& path) const {
        auto it = paths_.find(path);
        if (it != paths_.end()) return it->second;
        constexpr std::string_view kBad = "\xEF\xBF\xBD";
        if (path.size() < kBad.size() || std::string_view(path).substr(path.size() - kBad.size()) != kBad) return 0;
        std::string_view begins = std::string_view(path).substr(0, path.size() - kBad.size());
        std::uint32_t found = 0;
        for (const auto& [p, id] : paths_) {
            if (!starts(p, begins) || utf8_error(p) != begins.size()) continue;
            if (found) return 0;
            found = id;
        }
        return found;
    }

    // Each line is a function's place and name, how many bytes its frame takes, and whether that's
    // all of it, with tabs between.
    void read_stack(std::string_view s) {
        std::size_t at = 0;
        while (at < s.size()) {
            std::size_t e = std::min(s.find('\n', at), s.size());
            std::string_view l = s.substr(at, e - at);
            at = e + 1;
            std::size_t t = l.find('\t');
            if (t == std::string_view::npos) continue;
            std::size_t c = l.rfind(':', t);
            if (c == std::string_view::npos) continue;
            const Item* item = item_of(l.substr(c + 1, t - c - 1));
            long long bytes = std::atoll(std::string(l.substr(t + 1)).c_str());
            if (!item || !is_ours(item)) continue;
            most_stack_ = std::max(most_stack_, bytes);
            if (bytes < kBigFrame) continue;
            Span span = item->name_span.file ? item->name_span : item->span;
            add(span, "stack", "static", fn_name(item), "takes " + std::to_string(bytes) + " bytes of stack for each call",
                {{"bytes", std::to_string(bytes)}});
        }
    }

    void judge_loops() {
        for (auto& [key, l] : loops_) {
            if (!l.inner || key.first == 0) continue;
            inner_++;
            const Record* why = nullptr;
            std::size_t rank = std::size(kReasons);
            bool done = false, missed = false, straight = false;
            for (const Record& r : records_[key.first]) {
                if (r.line < l.first || r.line > l.last) continue;
                // The other pass works on straight code, such as a short loop written out, and says
                // something of each few operations it looks at.
                if (r.pass != "loop-vectorize") {
                    straight = straight || r.type == "Passed";
                    continue;
                }
                if (r.type == "Passed") {
                    done = true;
                    break;
                }
                missed = true;
                std::size_t k = 0;
                while (k < std::size(kReasons) && kReasons[k].name != r.name) k++;
                if (r.name == "MissedDetails") continue;
                if (!why || k < rank) {
                    why = &r;
                    rank = k;
                }
            }
            if (done || (straight && !missed)) {
                vectorized_++;
            } else if (l.simd) {
                by_hand_++;
            } else if (!missed) {
                gone_++;
            } else {
                std::string said = why ? why->text : "loop not vectorized";
                bool early = said.find("arly exit loop") != std::string::npos;
                std::string message = rank < std::size(kReasons) ? kReasons[rank].text : early ? kEarly : "clang says: " + said;
                add(l.span, "loop", "static", fn_name(l.fn), "no vectors: " + message,
                    {{"reason", json_text(why ? why->name : "MissedDetails")}, {"clang", json_text(said)}});
            }
        }
    }

    // --- the report --------------------------------------------------------------------------

    void sort_findings() {
        std::stable_sort(found_.begin(), found_.end(), [&](const Finding& a, const Finding& b) {
            if (a.span.file != b.span.file) return path(a) < path(b);
            if (a.span.begin != b.span.begin) return a.span.begin < b.span.begin;
            int k = std::string_view(a.kind).compare(b.kind);
            return k != 0 ? k < 0 : a.message < b.message;
        });
    }

    const std::string& path(const Finding& f) const { return sources_.file(f.span.file).path; }

    std::string processor() const {
        std::string flag = opt_.cpu.empty() ? std::string(release_cpu_flag(tc_.target)) : opt_.cpu;
        std::size_t eq = flag.find('=');
        return eq == std::string::npos ? flag : flag.substr(eq + 1);
    }

    std::size_t count(std::string_view kind) const {
        return static_cast<std::size_t>(std::count_if(found_.begin(), found_.end(), [&](const Finding& f) { return f.kind == kind; }));
    }

    void print_text() const {
        const term::Caps& c = term::out();
        for (const Finding& f : found_) {
            auto [line, col] = sources_.file(f.span.file).position(f.span.begin);
            std::string at = path(f) + ":" + std::to_string(line) + ":" + std::to_string(col) + ":";
            std::printf("%s %s: %s %s\n", term::bold(c, at).c_str(), term::accent(c, f.kind).c_str(), term::code(c, f.message, true).c_str(),
                        term::dim(c, std::string("[") + f.basis + "]").c_str());
        }
        auto some = [](std::size_t n, const char* one, const char* many) { return std::to_string(n) + " " + (n == 1 ? one : many); };
        std::string cycles = count("lock-order") ? ", " + some(count("lock-order"), "cycle of locks", "cycles of locks") : "";
        std::printf("%s%s, %s, %s, %s, %s%s\n", found_.empty() ? "" : "\n", some(count("allocation"), "allocation", "allocations").c_str(),
                    some(count("copy"), "implicit copy", "implicit copies").c_str(),
                    some(count("loop"), "loop without vectors", "loops without vectors").c_str(),
                    some(count("synchronization"), "wait that could go", "waits that could go").c_str(),
                    some(count("stack"), "large stack frame", "large stack frames").c_str(), cycles.c_str());
        std::printf("Of %s with no loop inside, %zu became vectors, %zu use them already and %zu left no loop behind.\n",
                    some(inner_, "loop", "loops").c_str(), vectorized_, by_hand_, gone_);
        std::printf("The largest stack frame is %lld bytes. Loops and frames are clang's for %s without ThinLTO, which may do better.\n",
                    most_stack_, processor().c_str());
    }

    void print_json() const {
        std::string s = "{\"schema\":1,\"tool\":\"calx analyze\",\"input\":" + json_text(opt_.input) + ",\"cpu\":" + json_text(processor()) +
                        ",\"lto\":false,\"loops\":{\"inner\":" + std::to_string(inner_) + ",\"vectorized\":" + std::to_string(vectorized_) +
                        ",\"by_hand\":" + std::to_string(by_hand_) + ",\"gone\":" + std::to_string(gone_) +
                        "},\"most_stack\":" + std::to_string(most_stack_) + ",\"findings\":[";
        for (std::size_t i = 0; i < found_.size(); i++) {
            const Finding& f = found_[i];
            const SourceFile& file = sources_.file(f.span.file);
            auto pos = [](std::pair<std::uint32_t, std::uint32_t> p) {
                return "{\"line\":" + std::to_string(p.first) + ",\"character\":" + std::to_string(p.second) + "}";
            };
            if (i) s += ',';
            s += "{\"kind\":\"" + std::string(f.kind) + "\",\"basis\":\"" + f.basis + "\",\"name\":" + json_text(f.fn) +
                 ",\"message\":" + json_text(f.message) + ",\"file\":" + json_text(file.path) + ",\"range\":{\"start\":" +
                 pos(file.editor_position(f.span.begin)) + ",\"end\":" + pos(file.editor_position(std::max(f.span.begin, f.span.end))) +
                 "},\"values\":{";
            for (std::size_t k = 0; k < f.values.size(); k++) {
                if (k) s += ',';
                s += "\"" + std::string(f.values[k].first) + "\":" + f.values[k].second;
            }
            s += "}}";
        }
        s += "]}\n";
        std::fwrite(s.data(), 1, s.size(), stdout);
    }

    const Program& prog_;
    const Sources& sources_;
    const Names& names_;
    const std::vector<CFile>& files_;
    const Toolchain& tc_;
    const AnalyzeOptions& opt_;

    std::unordered_map<std::string, std::uint32_t> paths_;          // each source file, as `#line` has it
    std::string own_;                                               // the program's own package's folder
    std::vector<std::string> others_;                               // and those of the packages it uses
    std::unordered_set<const Expr*> unused_;                        // what `_ = e` works out
    std::unordered_map<std::string_view, const Item*> items_;       // each function, by its name in C
    std::unordered_map<const Expr*, Around> around_;                // each expression of the functions the report is about
    std::unordered_set<const Expr*> on_stack_;                      // list literals whose elements are on the stack
    struct CallOf {
        const Item* from;
        const Item* to;
        bool in_loop;
    };
    std::vector<CallOf> calls_;
    std::unordered_set<const Item*> looped_;                        // called on each pass of a loop
    std::map<std::pair<std::uint32_t, std::uint32_t>, Loop> loops_;  // by file and offset
    std::unordered_set<std::string> may_;                           // the C functions that may take memory
    std::unordered_map<std::uint32_t, std::vector<Record>> records_;  // for each source file
    std::unordered_set<std::string> seen_;
    std::vector<Finding> found_;
    std::map<std::tuple<const Type*, const Local*, std::vector<std::uint32_t>>, std::size_t> lock_ids_;
    std::unordered_map<const Item*, Locking> locking_;              // what each function does with locks
    Orders globals_, fields_;                           // of the `Global`s, and of the fields of each type
    std::unordered_map<const Local*, const Expr*> first_;           // what a `let` gives its variable
    std::unordered_map<const Local*, Holding> from_;                // the `Global` a variable's value was taken from
    std::vector<Holding> missed_;                                   // what isn't held after a function's exits so far, as wasn't taken
    std::set<std::set<std::string>> cycles_;                        // told of, by their places
    std::set<std::set<std::pair<const Type*, std::uint32_t>>> cycles_by_field_;  // and by the fields its locks are
    // For the function whose locks are being looked at.
    const Item* fn_ = nullptr;
    Locking made_;
    At now_;
    Ways ways_;
    std::vector<At> outs_;  // for each loop and closure around, what's held where it's left early
    std::size_t in_closure_ = 0;
    std::size_t depth_ = 0;
    bool ended_ = false;
    bool report_orders_ = true;
    bool limited_ = false;
    std::size_t inner_ = 0, vectorized_ = 0, by_hand_ = 0, gone_ = 0;
    long long most_stack_ = 0;
};

}  // namespace

void trim_analyses(const std::string& cache) {
    std::error_code ec;
    std::vector<fs::path> old;
    for (const fs::directory_entry& e : fs::directory_iterator(fs::path(cache) / "analyze", ec)) {
        std::error_code err;
        auto at = fs::last_write_time(e.path(), err);
        if (!err && fs::file_time_type::clock::now() - at > std::chrono::hours(1)) old.push_back(e.path());
    }
    for (const fs::path& p : old) fs::remove_all(p, ec);
}

int analyze(const Program& program, const Sources& sources, const Names& names, const std::vector<CFile>& files, const Toolchain& tc,
            const AnalyzeOptions& options) {
    return Analysis(program, sources, names, files, tc, options).run();
}

}  // namespace calx
