#include "contracts.h"

#include <algorithm>
#include <functional>
#include <map>
#include <set>
#include <unordered_map>
#include <unordered_set>

namespace calx {

namespace {

constexpr std::string_view kNames[kAssumptions] = {"no_alloc", "no_blocking", "no_hidden_copies", "bounded",    "no_panic",
                                                   "realtime", "copies",      "copies_on_device", "reads_back", "transfers"};

// What a function can do has a letter for each. contracts_runtime.cpp says what most of them are. The rest:
// `U` goes round a loop with no bound, `A` one that tries something other threads change until it works,
// `Q` calls itself, `D` copies on a device, `B` reads back from one, and `V` hands a resource over.
using Bits = std::uint32_t;
struct Word {
    char letter;
    std::string_view name;     // in a report
    std::string_view does;     // after "can"
    std::string_view instead;  // what to do about it
};
constexpr Word kWords[] = {
    {'X', "unknown", "run code that isn't known", "pass what it needs as a value, or a closure to a function that's generic over it"},
    {'t', "terminal", "use the terminal", "keep what happened in numbers, and print them outside"},
    {'F', "files", "use files", "leave files to a thread that can wait"},
    {'N', "network", "use the network", "leave the network to a thread that can wait"},
    {'P', "processes", "use other processes or signals", "do it before, or on another thread"},
    {'E', "environment", "read the environment", "read it once at the start, and pass the value on"},
    {'G', "globals", "use what the whole program shares", "make it at the start, and pass it on"},
    {'T', "threads", "use threads or queues", "start threads before, and share memory made at the start with them"},
    {'R', "random", "use the system's random numbers", "take the numbers from a generator that's passed in"},
    {'w', "waits", "wait", "leave the waiting to another thread"},
    {'a', "allocates", "allocate memory", "make room for it before, or write into a buffer that's passed in"},
    {'A', "retries", "try again until it works, however long that takes", "try a fixed number of times, and say so when none of them worked"},
    {'U', "unbounded", "go round a loop with no bound that shows", "go over a range, or count to a number that's fixed before the loop"},
    {'Q', "recursion", "call itself", "use a loop over a range, with what's left to do in a buffer"},
    {'l', "locks", "wait for a lock", "do it before, or on a thread that can wait"},
    {'s', "spins", "wait in a busy loop", "do it on a thread that can wait"},
    {'f', "frees", "give memory back", "keep it, and drop it outside, such as where it was made"},
    {'B', "reads back", "read back from a device", "read what an earlier turn asked for, or leave it to another thread"},
    {'D', "copies on a device", "copy on a device", "use the resource where it is"},
    {'V', "transfers", "hand a resource over", "hand it over outside"},
    {'c', "copies", "copy a buffer", "take a view, or write `.copy()` where the copy is meant"},
    {'p', "panics", "panic", "go over what's there with `for`, use what gives an optional, or give back an error"},
    {'C', "clock", "read a clock", ""},
    {'y', "system", "ask the system for something", ""},
};
constexpr int kLetters = sizeof kWords / sizeof kWords[0];
static_assert(kWords[kLetters - 1].letter == 'y');

constexpr Bits bits(std::string_view letters) {
    Bits b = 0;
    for (char c : letters) {
        for (int i = 0; i < kLetters; i++) {
            if (kWords[i].letter == c) b |= Bits{1} << i;
        }
    }
    return b;
}
// What to say first of a call that does several things: the most telling of them.
constexpr std::string_view kOrder = "XQAtFNPERGwTafslUBDVcp";
int first_of(Bits b) {
    for (char c : kOrder) {
        for (int i = 0; i < kLetters; i++) {
            if (kWords[i].letter == c && (b & (Bits{1} << i))) return i;
        }
    }
    return 0;
}

// What each contract refuses. Giving memory back can wait for the allocator's lock, so what refuses
// waiting refuses that and allocating too.
Bits refused(std::uint16_t contract) {
    switch (contract) {
        case ct_no_alloc: return bits("Xa");
        case ct_no_blocking: return bits("XaflwstFNPTRA");
        case ct_no_hidden_copies: return bits("XcDBV");
        case ct_bounded: return bits("XsUAQ");
        case ct_no_panic: return bits("Xp");
        default: return bits("XaflwstFNPEGTRUAQB");
    }
}
constexpr std::uint16_t kRealtime = ct_no_alloc | ct_no_blocking | ct_bounded;
// What `said` holds a function to, counting what `realtime` covers. `realtime` refuses more than the
// three it covers do, such as reading the environment, so they don't come to it.
bool covers(std::uint16_t said, std::uint16_t contract) {
    return (said & contract) || ((said & ct_realtime) && (contract & kRealtime));
}

// ---------------------------------------------------------------------------------------------
// The emitter's C.

bool word_char(char c) { return (c >= 'a' && c <= 'z') || (c >= 'A' && c <= 'Z') || (c >= '0' && c <= '9') || c == '_'; }

// Its tokens, without comments, and with a string or a number as `"` or `0`. A line that starts with `#`
// is one token.
std::vector<std::string_view> tokens(std::string_view s) {
    std::vector<std::string_view> out;
    std::size_t i = 0;
    bool line_start = true;
    while (i < s.size()) {
        char c = s[i];
        if (c == '\n') {
            line_start = true;
            i++;
        } else if (c == ' ' || c == '\t' || c == '\r') {
            i++;
        } else if (c == '#' && line_start) {
            std::size_t end = s.find('\n', i);
            if (end == std::string_view::npos) end = s.size();
            out.push_back(s.substr(i, end - i));
            i = end;
        } else {
            line_start = false;
            if (c == '/' && i + 1 < s.size() && s[i + 1] == '/') {
                i = std::min(s.find('\n', i), s.size());
            } else if (c == '/' && i + 1 < s.size() && s[i + 1] == '*') {
                std::size_t end = s.find("*/", i + 2);
                i = end == std::string_view::npos ? s.size() : end + 2;
            } else if (c == '"' || c == '\'') {
                std::size_t j = i + 1;
                while (j < s.size() && s[j] != c) j += s[j] == '\\' ? 2 : 1;
                out.push_back("\"");
                i = std::min(j + 1, s.size());
            } else if (c >= '0' && c <= '9') {
                std::size_t j = i;
                while (j < s.size() && (word_char(s[j]) || s[j] == '.' || ((s[j] == '+' || s[j] == '-') && (s[j - 1] == 'p' || s[j - 1] == 'P')))) j++;
                out.push_back("0");
                i = j;
            } else if (word_char(c)) {
                std::size_t j = i;
                while (j < s.size() && word_char(s[j])) j++;
                out.push_back(s.substr(i, j - i));
                i = j;
            } else {
                std::size_t n = c == '-' && i + 1 < s.size() && s[i + 1] == '>' ? 2 : 1;
                out.push_back(s.substr(i, n));
                i += n;
            }
        }
    }
    return out;
}

bool is_name(std::string_view t) { return !t.empty() && word_char(t[0]) && !(t[0] >= '0' && t[0] <= '9'); }
bool starts(std::string_view s, std::string_view with) { return s.substr(0, with.size()) == with; }

// Words of C's and of clang's that are written like a call, and do nothing but work something out.
bool c_word(std::string_view t) {
    static const std::unordered_set<std::string_view> words = {
        "if", "for", "while", "switch", "return", "sizeof", "do", "else", "case", "goto", "defined", "asm", "volatile",
        "_Alignof", "_Alignas", "_Static_assert", "__typeof__", "__attribute__", "__asm__", "__extension__", "offsetof"};
    return words.count(t) != 0 || starts(t, "__builtin_") || starts(t, "__atomic_");
}

struct Call {
    std::string name;    // as `c_calls` has it
    std::string on;      // `->vt->m0`: the C type of the `dyn`; `(f)`: the function `f` is, when that shows
    std::string given;   // a function's name on its own, given to a call of this
    bool to_text = false;  // while what's printed goes into a string
};

// Goes over the tokens of a function's body, or of a piece of one, and gives `each` its calls.
struct Reader {
    const std::vector<std::string_view>& t;
    std::size_t from, to;

    // A panic's block: from the `{` around `cx_panic_begin` to its `}`, for all that's in it is on the
    // way to the panic. When it can be left before, as by a `try` in the message, only what comes after
    // `cx_panic_begin` is.
    std::vector<std::pair<std::size_t, std::size_t>> dying;
    std::vector<char> in_dying;                       // for each token from `from`, whether it's in one
    std::unordered_set<std::string_view> only_dying;  // the temporaries only those give a value

    Reader(const std::vector<std::string_view>& tokens, std::size_t a, std::size_t b) : t(tokens), from(a), to(b) {
        std::vector<std::size_t> open;
        struct Has {
            std::size_t panic = 0;  // where it begins
            bool ended = false, left = false, left_after = false;
        };
        std::vector<Has> has;
        for (std::size_t i = from; i < to; i++) {
            if (t[i] == "{") {
                open.push_back(i);
                has.emplace_back();
            } else if (t[i] == "}" && !open.empty()) {
                if (has.back().panic && !has.back().left_after) dying.emplace_back(has.back().left ? has.back().panic : open.back(), i);
                open.pop_back();
                has.pop_back();
            } else if (has.empty()) {
                continue;
            } else if (t[i] == "cx_panic_begin") {
                has.back().panic = i;
            } else if (t[i] == "cx_panic_end") {
                has.back().ended = true;
            } else if (t[i] == "return" || t[i] == "goto" || t[i] == "break" || t[i] == "continue") {
                for (Has& h : has) {
                    if (!h.ended) (h.panic ? h.left_after : h.left) = true;
                }
            }
        }
        if (dying.empty()) return;
        std::vector<int> change(to - from + 1, 0);
        for (auto [a, b] : dying) {
            if (a + 1 >= b) continue;
            change[a + 1 - from]++;
            change[b - from]--;
        }
        in_dying.resize(to - from);
        for (std::size_t i = 0, depth = 0; i < in_dying.size(); i++) {
            depth += static_cast<std::size_t>(change[i]);
            in_dying[i] = depth != 0;
        }
        std::unordered_set<std::string_view> elsewhere;
        for (std::size_t i = from; i + 1 < to; i++) {
            if (!starts(t[i], "cx_t") || t[i + 1] != "=" || (i + 2 < to && t[i + 2] == "=")) continue;
            if (is_dying(i)) only_dying.insert(t[i]);
            // Declared, with nothing in it: `T cx_t1 = (T){0};`.
            else if (!(i > from && (is_name(t[i - 1]) || t[i - 1] == "*") && i + 8 < to && t[i + 2] == "(" && t[i + 4] == ")" &&
                       t[i + 5] == "{" && t[i + 6] == "0" && t[i + 7] == "}")) elsewhere.insert(t[i]);
        }
        for (std::string_view x : elsewhere) only_dying.erase(x);
    }

    bool is_dying(std::size_t i) const { return !in_dying.empty() && in_dying[i - from]; }

    std::size_t opening(std::size_t close) const {
        int depth = 0;
        for (std::size_t i = close + 1; i-- > from;) {
            if (t[i] == ")" || t[i] == "]" || t[i] == "}") depth++;
            else if ((t[i] == "(" || t[i] == "[" || t[i] == "{") && --depth == 0) return i;
        }
        return from;
    }

    // All of it: what's called with `(...)(x)` can only be told from a cast by its whole text.
    std::string text(std::size_t a, std::size_t b) const {
        std::string s;
        for (std::size_t i = a; i < b; i++) {
            if (!s.empty() && word_char(s.back()) && word_char(t[i][0])) s += ' ';
            s += t[i];
        }
        return s;
    }

    // The type `x` is declared with, as `cx_dyn_Shape` in `const cx_dyn_Shape* x`.
    std::string_view declared(std::string_view x) const {
        for (std::size_t i = from + 1; i < to; i++) {
            if (t[i] != x) continue;
            std::size_t k = i;
            while (k > 0 && (t[k - 1] == "*" || t[k - 1] == "restrict" || t[k - 1] == "const")) k--;
            if (k < i && k > 0 && is_name(t[k - 1])) return t[k - 1];
        }
        return {};
    }

    // The name `x` is given as its value, when it's given one once: `F x = double;`. Worked out for all
    // names at once, as each `(T)` that may be one is asked about.
    std::string_view only_value(std::string_view x) const {
        if (!valued) {
            valued = true;
            for (std::size_t i = from + 1; i + 3 < to; i++) {
                if (t[i] == "&") values[t[i + 1]] = {};
                if (t[i + 1] != "=" || t[i + 2] == "=" || !is_name(t[i]) || t[i - 1] == "." || t[i - 1] == "->") continue;
                bool plain = is_name(t[i + 2]) && t[i + 3] == ";" && is_name(t[i - 1]);
                auto [it, first] = values.try_emplace(t[i], plain ? t[i + 2] : std::string_view());
                if (!first) it->second = {};
            }
        }
        auto it = values.find(x);
        return it == values.end() ? std::string_view() : it->second;
    }
    mutable bool valued = false;
    mutable std::unordered_map<std::string_view, std::string_view> values;  // "" for more than one, or none that's a name

    // Each call, with where its name is.
    void each(const std::function<void(Call&&, std::size_t)>& give) const {
        std::vector<std::string> called;  // for each `(` that's open, what's called with it, or ""
        int text_depth = 0;
        for (std::size_t i = from; i < to; i++) {
            std::string_view x = t[i];
            if (x[0] == '#') continue;
            if (x == ")") {
                if (!called.empty()) called.pop_back();
                continue;
            }
            bool dead = is_dying(i);
            if (x == "(") {
                std::string name;
                if (i > from) {
                    std::string_view p = t[i - 1];
                    if (is_name(p) && !c_word(p)) {
                        bool member = i >= from + 2 && (t[i - 2] == "->" || t[i - 2] == ".");
                        Call c;
                        if (member && i >= from + 5 && t[i - 3] == "vt" && t[i - 4] == "->") {
                            c.name = "->vt->" + std::string(p);
                            c.on = declared(t[i - 5]);
                        } else {
                            c.name = member ? "(" + text(i >= from + 3 ? i - 3 : from, i) + ")" : std::string(p);
                        }
                        c.to_text = text_depth > 0;
                        name = c.name;
                        bool nothing = starts(p, "cx_drop_") && i + 2 < to && t[i + 1] == "&" && only_dying.count(t[i + 2]);
                        if (p == "cx_fmt_begin") text_depth++;
                        else if (p == "cx_fmt_end" && text_depth) text_depth--;
                        if ((!dead || p == "cx_panic_begin") && !nothing) give(std::move(c), i - 1);
                    } else if (p == ")" || p == "]") {
                        std::size_t a = opening(i - 1);
                        std::string_view before = a > from ? t[a - 1] : std::string_view();
                        // `if (c) (void)x`, and `sizeof(T)`, end the same way.
                        if (p == "]" || !(is_name(before) && c_word(before) && before != "return" && before != "else")) {
                            Call c;
                            c.name = text(a, i);
                            for (std::string_view v = a + 3 == i ? t[a + 1] : std::string_view(); !v.empty(); v = only_value(v)) {
                                if (c.on == v) break;
                                c.on = v;
                            }
                            name = c.name;
                            if (!dead) give(std::move(c), a);
                        }
                    }
                }
                called.push_back(std::move(name));
                continue;
            }
            // A name on its own that a call is given: a function's, when there's one of that name.
            if (!dead && is_name(x) && !called.empty() && !called.back().empty() && (i + 1 == to || t[i + 1] != "(")) {
                std::string_view p = i > from ? t[i - 1] : std::string_view();
                if (p == "->" || p == ".") continue;
                Call c;
                c.name = called.back();
                c.given = x;
                give(std::move(c), i);
            }
        }
    }
};

struct CFunction {
    std::string name;
    std::vector<Call> calls;
};
struct CText {
    std::vector<CFunction> fns;
    std::unordered_set<std::string> types;                         // the names of the types it declares
    std::unordered_map<std::string, std::vector<std::vector<std::string>>> tables;  // of a `dyn`, by its C type
    struct Template {
        std::string file;
        std::string name;
        std::vector<Call> compares, drops, copies;
    };
    std::vector<Template> templates;
};

void read_c(std::string_view text, CText& out) {
    std::vector<std::string_view> t = tokens(text);
    CText::Template next;
    auto closing = [&](std::size_t open) {
        int depth = 0;
        for (std::size_t i = open; i < t.size(); i++) {
            if (t[i] == "{") depth++;
            else if (t[i] == "}" && --depth == 0) return i;
        }
        return t.size() - 1;
    };
    std::size_t statement = 0;  // where the declaration being read starts
    for (std::size_t i = 0; i < t.size(); i++) {
        std::string_view x = t[i];
        if (x[0] == '#') {
            statement = i + 1;
            std::vector<std::string_view> d = tokens(x.substr(1));
            if (d.size() > 2 && d[0] == "define") {
                auto ends = [&](std::string_view e) { return d[1].size() > e.size() && d[1].substr(d[1].size() - e.size()) == e; };
                if (ends("_NAME")) {
                    next.name = d[2];
                } else if (d[2] == "(") {
                    std::vector<Call>& into = d[1].find("_DROP") != std::string_view::npos   ? next.drops
                                              : d[1].find("_COPY") != std::string_view::npos ? next.copies
                                                                                             : next.compares;
                    std::size_t body = 3;
                    while (body < d.size() && d[body] != ")") body++;
                    Reader(d, std::min(body + 1, d.size()), d.size()).each([&](Call&& c, std::size_t) { into.push_back(std::move(c)); });
                }
            } else if (d.size() > 1 && d[0] == "include") {
                std::size_t a = x.find('"'), b = x.rfind('"');
                if (a != b && !next.name.empty()) {
                    next.file = x.substr(a + 1, b - a - 1);
                    out.templates.push_back(std::move(next));
                }
                next = {};
            }
            continue;
        }
        if (x == ";") {
            if (t[statement] == "typedef") {
                for (std::size_t k = i; k-- > statement;) {
                    if (k > 0 && t[k] == "*" && t[k - 1] == "(" && is_name(t[k + 1])) {
                        out.types.insert(std::string(t[k + 1]));
                        break;
                    }
                }
                if (is_name(t[i - 1])) out.types.insert(std::string(t[i - 1]));
            }
            statement = i + 1;
            continue;
        }
        if (x != "{") continue;
        std::size_t end = closing(i);
        std::string_view before = i ? t[i - 1] : std::string_view();
        if (before == ")") {
            // The name before the parameters, past any `__attribute__((...))` after them.
            std::size_t k = i - 1;
            for (;;) {
                k = Reader(t, statement, i).opening(k);
                if (k > statement && t[k - 1] == "__attribute__") k -= 2;
                else break;
            }
            CFunction f;
            f.name = k > statement ? std::string(t[k - 1]) : std::string();
            Reader r(t, statement, end + 1);
            r.each([&](Call&& c, std::size_t at) {
                if (at > i) f.calls.push_back(std::move(c));
            });
            out.fns.push_back(std::move(f));
            statement = end + 1;
        } else if (before == "=") {
            // `static const struct cx_dyn_Shape_vt cx_vtab_... = { drop, copy, m0, ... };`
            for (std::size_t k = statement; k + 1 < i; k++) {
                std::string_view n = t[k];
                if (t[k] != "struct" || !starts(t[k + 1], "cx_dyn_")) continue;
                n = t[k + 1];
                if (n.size() < 3 || n.substr(n.size() - 3) != "_vt") continue;
                std::vector<std::string> fields;
                for (std::size_t m = i + 1; m < end; m++) {
                    if (is_name(t[m])) fields.push_back(std::string(t[m]));
                }
                out.tables[std::string(n.substr(0, n.size() - 3))].push_back(std::move(fields));
            }
        }
        i = end;
    }
}

// ---------------------------------------------------------------------------------------------
// The source, for what the C doesn't say: loops, and whole values that are copied.

struct Fact {
    Bits does;
    Span at;
    std::string what;  // all of it, such as "this copies part of a list"
    // Calls made on each turn, including an iterator's implicit next().
    Span repeated = {};
    const Item* next = nullptr;
};
constexpr const char* kTriesAgain = "this loop tries again until it works, with no bound on how often";

// A store cannot tell a loop whether to try again.
bool reads_atomic(BMethod m) {
    return m >= BMethod::ptr_atomic_load_relaxed && m <= BMethod::ptr_atomic_fetch_and_acq_rel &&
           m != BMethod::ptr_atomic_store_relaxed && m != BMethod::ptr_atomic_store_release && m != BMethod::ptr_atomic_store_seq_cst;
}

// A place a loop's condition reads or its body changes: a local, then its fields, up to an index.
struct Place {
    const Local* root = nullptr;
    std::vector<std::uint32_t> path;
    const Type* indexed = nullptr;  // what the first index is on
    bool length = false;            // only how long it is
};
bool place_of(const Expr* e, Place& p) {
    switch (e->kind) {
        case ExprKind::name:
        case ExprKind::self: p.root = e->local; return e->local != nullptr;
        case ExprKind::field:
            if (!e->lhs || !place_of(e->lhs, p)) return false;
            if (!p.indexed) p.path.push_back(e->field_index);
            return true;
        case ExprKind::index:
        case ExprKind::slice:
            if (!e->lhs || !place_of(e->lhs, p)) return false;
            if (!p.indexed) p.indexed = e->lhs->type;
            return true;
        case ExprKind::unwrap: return e->lhs && place_of(e->lhs, p);
        default: return false;
    }
}
bool meets(const Place& changed, const Place& read) {
    if (changed.root != read.root) return false;
    std::size_t n = std::min(changed.path.size(), read.path.size());
    if (!std::equal(changed.path.begin(), changed.path.begin() + static_cast<std::ptrdiff_t>(n), read.path.begin())) return false;
    // Changing an element leaves the length as it is.
    if (changed.indexed && read.length && changed.path.size() == read.path.size()) {
        TypeKind k = changed.indexed->kind;
        return k != TypeKind::list && k != TypeKind::array && k != TypeKind::deque;
    }
    return true;
}

bool only_reads(BMethod m) {
    switch (m) {
        case BMethod::copy: case BMethod::len: case BMethod::is_empty: case BMethod::capacity: case BMethod::contains:
        case BMethod::starts_with: case BMethod::ends_with: case BMethod::byte_at: case BMethod::get: case BMethod::cmp:
        case BMethod::first: case BMethod::last: case BMethod::peek: case BMethod::find: case BMethod::find_last:
        case BMethod::ptr_read: case BMethod::ptr_add: case BMethod::ptr_is_null: case BMethod::ptr_addr: case BMethod::ptr_cast:
        case BMethod::ptr_read_at: case BMethod::ptr_write_at: case BMethod::ptr_write: case BMethod::ptr_atomic_load_relaxed:
        case BMethod::ptr_atomic_load_acquire: case BMethod::as_ptr: case BMethod::simd_movemask: case BMethod::simd_store:
        case BMethod::list_sum: case BMethod::list_min: case BMethod::list_max: return true;
        default: return false;
    }
}

class Facts {
public:
    explicit Facts(bool wasm32) : wasm32_(wasm32) {}

    std::vector<Fact> of(const Item* f, bool in_std) {
        in_std_ = in_std;
        out_.clear();
        pointed_.clear();
        if (f->body) {
            // What the function has a pointer to, or a closure that changes it, can change at any call.
            walk(f->body, [&](Expr* e, Stmt*) {
                if (!e) return;
                if (e->kind == ExprKind::call && e->builtin == Builtin::addr_of && !e->args.empty() && e->args[0].is_mut) {
                    Place p;
                    if (place_of(e->args[0].value, p)) pointed_.insert(p.root);
                }
                if (e->kind == ExprKind::closure && e->item) pointed_.insert(e->item->changes.begin(), e->item->changes.end());
            });
            block(f->body);
        }
        return std::move(out_);
    }

    // An atomic result can guide a retry unless the code explicitly discards it.
    // Look through the block in `_ = unsafe { p.atomic_fetch_add_relaxed(1) }`.
    static bool observes(Block* body) {
        if (!body) return false;
        bool found = false;
        std::unordered_set<Expr*> discarded;
        walk(body, [&](Expr* e, Stmt* s) {
            if (s && s->kind == StmtKind::assign && s->target->kind == ExprKind::name && !s->target->local) {
                Expr* value = s->value;
                while (value && (value->kind == ExprKind::block || value->kind == ExprKind::unsafe_block)) value = value->block->tail;
                if (value) discarded.insert(value);
            }
            if (e && reads_atomic(e->bmethod) && !discarded.count(e)) found = true;
        });
        return found;
    }

private:
    // Whether `e` is a function value that any function could be in.
    static bool any_function(const Expr* e) {
        const Type* t = e->type;
        if (t && t->kind == TypeKind::optional) t = t->elem;
        if (!t || t->kind != TypeKind::fn_) return false;
        if (e->kind == ExprKind::call && e->call == CallKind::some && !e->args.empty()) return any_function(e->args[0].value);
        return e->kind != ExprKind::none_lit && e->kind != ExprKind::closure && !(e->kind == ExprKind::name && e->ref == Ref::fn);
    }

    std::vector<Fact> out_;
    bool wasm32_;
    bool in_std_ = false;  // where the table of the runtime's functions says what's done with one
    std::unordered_set<const Local*> pointed_;

    void expr(Expr* e) {
        if (!e || e->kind == ExprKind::closure) return;
        if (e->kind == ExprKind::loop) loop(e->span, nullptr, e->block);
        if (e->kind == ExprKind::slice && e->type && e->type->kind == TypeKind::list) {
            out_.push_back({bits("c"), e->span, "this copies part of a list"});
        }
        if (!in_std_ && e->kind == ExprKind::call && e->item && e->item->is_extern) {
            for (const auto& a : e->args) {
                if (a.value && any_function(a.value)) {
                    out_.push_back({bits("X"), a.value->span, "a C function can call this function value, so what it does isn't known"});
                }
            }
        }
        each_child(e, [&](Expr* c) { expr(c); }, [&](Block* b) { block(b); });
    }

    void block(Block* b) {
        for (Stmt* s : b->stmts) {
            if (s->kind == StmtKind::while_) loop(s->span, s->cond, s->body);
            if (s->kind == StmtKind::for_) {
                if (s->iter_next || (s->value && s->value->kind == ExprKind::range && !s->value->rhs)) {
                    loop(s->value->span, nullptr, s->body, s);
                }
            }
        }
        each_child(b, [&](Expr* c) { expr(c); }, [&](Block* c) { block(c); });
    }

    // Everything in a loop's body but closures, whose captured changes are noted where they're made.
    template <class F>
    static void walk(Block* b, const F& each) {
        std::function<void(Expr*)> e;
        std::function<void(Block*)> bl = [&](Block* x) {
            for (Stmt* s : x->stmts) each(nullptr, s);
            each_child(x, [&](Expr* c) { e(c); }, [&](Block* c) { bl(c); });
        };
        e = [&](Expr* x) {
            if (!x) return;
            each(x, nullptr);
            if (x->kind == ExprKind::closure) return;
            each_child(x, [&](Expr* c) { e(c); }, [&](Block* c) { bl(c); });
        };
        bl(b);
    }

    void loop(Span at, Expr* cond, Block* body, Stmt* over = nullptr) {
        Block condition;
        condition.tail = cond;
        if (cond && counts(cond, body, &condition)) return;
        if (observes(body) || observes(&condition)) {
            out_.push_back({bits("A"), at, kTriesAgain});
            return;
        }
        Expr* next = over ? over->iter_next : nullptr;
        const char* why = next ? "this goes round until the iterator ends, with no bound that shows"
                               : over ? "this range has no end" : "this loop has no bound that shows";
        out_.push_back({bits("U"), at, why, over ? body->span : at, next ? next->item : nullptr});
    }

    // Whether the loop counts: some part of its condition that has to hold compares a local with a
    // number nothing in the loop changes, and each turn takes the local a step nearer to it, without
    // going past the end of its type and round to the other side.
    bool counts(Expr* cond, Block* body, Block* condition) const {
        if (cond->kind == ExprKind::binary && cond->op == Op::log_and) return counts(cond->lhs, body, condition) || counts(cond->rhs, body, condition);
        if (cond->kind != ExprKind::binary || !cond->lhs || !cond->rhs) return false;
        for (bool flip : {false, true}) {
            Expr* i = flip ? cond->rhs : cond->lhs;
            Expr* bound = flip ? cond->lhs : cond->rhs;
            int way = 0;
            if (cond->op == Op::lt || cond->op == Op::le) way = flip ? -1 : 1;
            if (cond->op == Op::gt || cond->op == Op::ge) way = flip ? 1 : -1;
            // `i + 32 <= n` counts as `i <= n` does.
            if (i->kind == ExprKind::binary && i->op == Op::add && i->rhs->has_bits) i = i->lhs;
            if (!way || i->kind != ExprKind::name || !i->local || i->type->kind != TypeKind::int_) continue;
            std::vector<Place> reads;
            if (!fixed(bound, reads)) continue;
            Place self;
            self.root = i->local;
            bool fine = !pointed_.count(i->local);
            for (const Place& r : reads) fine = fine && !pointed_.count(r.root);
            // The furthest one turn takes it. A step in a loop inside this one can be taken any number of times.
            Far paths = furthest(body, i->local, way);
            if (paths.zero_on || paths.zero_back) continue;
            std::int64_t most = std::max<std::int64_t>(paths.most(), 1);
            walk(body, [&](Expr* e, Stmt* s) {
                auto none = [&](Expr*, Stmt* x) { fine = fine && !(x && x->kind == StmtKind::assign && is_name_of(x->target, i->local)); };
                if (e && e->kind == ExprKind::loop) walk(e->block, none);
                if (!s || (s->kind != StmtKind::while_ && s->kind != StmtKind::for_)) return;
                Block one;
                one.stmts = Slice<Stmt*>({&s, 1});
                walk(&one, none);
            });
            auto change = [&](const Expr* e) {
                Place p;
                if (!place_of(e, p)) return;
                if (meets(p, self)) fine = false;
                for (const Place& r : reads) fine = fine && !meets(p, r);
            };
            // Every conjunct runs inside the loop. Even a forward step in the condition
            // would invalidate the maximum distance computed for the body.
            bool testing = true;
            auto changes_place = [&](Expr* e, Stmt* s) {
                if (s) {
                    if (s->kind == StmtKind::assign) {
                        if (testing || !is_name_of(s->target, i->local) || step(s, i->local) * way <= 0) change(s->target);
                    }
                    if ((s->kind == StmtKind::for_ && s->iter_mut) || (s->kind == StmtKind::let && s->by_mut)) change(s->value);
                    return;
                }
                for (const Arg& a : e->args) {
                    if (a.is_mut) change(a.value);
                }
                if (e->moves || (e->kind == ExprKind::call && e->builtin == Builtin::addr_of)) change(e->moves ? e : e->args[0].value);
                if (e->by_mut && (e->parts->scrutinee || e->cond)) change(e->parts->scrutinee ? e->parts->scrutinee : e->cond);
                if (e->kind == ExprKind::closure && e->item) {
                    for (const Local* l : e->item->changes) {
                        fine = fine && l != i->local;
                        for (const Place& r : reads) fine = fine && l != r.root;
                    }
                }
                if (e->kind != ExprKind::call || !e->callee || !e->callee->lhs) return;
                bool changes = false;
                if (e->call == CallKind::method && e->item && e->item->params.size()) changes = e->item->params[0].mode != ParamMode::read;
                else if (e->call == CallKind::dyn) changes = static_cast<ParamMode>(e->callee->lhs->type->modes[e->field_index]) != ParamMode::read;
                else if (e->call == CallKind::builtin_method) changes = !only_reads(e->bmethod);
                if (changes) change(e->callee->lhs);
            };
            walk(condition, changes_place);
            testing = false;
            walk(body, changes_place);
            bool touches = cond->op == Op::le || cond->op == Op::ge || cond->lhs->kind == ExprKind::binary || cond->rhs->kind == ExprKind::binary;
            if (fine && ends(bound, i->type, way, most, touches)) return true;
        }
        return false;
    }

    static bool is_name_of(const Expr* e, const Local* l) { return e && e->kind == ExprKind::name && e->local == l; }

    // Whether a count that goes past `bound` by a step of up to `most` is still a number of its type,
    // rather than one on the other side of the bound. `touches`: it goes on at the bound itself.
    bool ends(const Expr* bound, const Type* t, int way, std::int64_t most, bool touches) const {
        if (most == 1 && !touches) return true;
        if (way > 0 && bound->kind == ExprKind::call && bound->bmethod == BMethod::len) return true;
        if (!bound->has_bits) return false;
        int width = t->is_usize && wasm32_ ? 32 : t->bits;
        if (t->is_signed) {
            std::int64_t b = static_cast<std::int64_t>(bound->const_bits << (64 - width)) >> (64 - width);
            std::int64_t high = static_cast<std::int64_t>((std::uint64_t{1} << (width - 1)) - 1);
            return way > 0 ? b <= high - most : b >= -high + most;
        }
        std::uint64_t high = width == 64 ? ~std::uint64_t{0} : (std::uint64_t{1} << width) - 1;
        std::uint64_t b = bound->const_bits, by = static_cast<std::uint64_t>(most);
        // Several individually valid steps can add up to a full turn of the counter.
        return by <= high && (way > 0 ? b <= high - by : b >= by);
    }

    // How far `i += 1` and the like take `l`, below 0 for down, or 0 when that can't be told.
    static std::int64_t step(const Stmt* s, const Local* l) {
        const Expr* by = s->value;
        Op op = s->op;
        if (!s->compound) {
            if (!by || by->kind != ExprKind::binary || !is_name_of(by->lhs, l)) return 0;
            op = by->op;
            by = by->rhs;
        }
        if (!by || !by->has_bits || by->type->kind != TypeKind::int_) return 0;
        auto n = static_cast<std::int64_t>(by->const_bits);
        if (n <= 0 || n > 4096) return 0;
        return op == Op::add ? n : op == Op::sub ? -n : 0;
    }

    // How far a piece of a loop's body takes `l`, at most: where it goes on to what's after it, and where
    // it goes back to the loop's start. -1 for a way it doesn't go.
    struct Far {
        std::int64_t on, back;
        // A maximum alone hides a branch that reaches the next turn without taking a step.
        bool zero_on, zero_back;
        Far(std::int64_t on_ = 0, std::int64_t back_ = -1) : on(on_), back(back_), zero_on(on == 0), zero_back(back == 0) {}
        std::int64_t most() const { return std::max(on, back); }
        void then(const Far& next) {
            if (on < 0) return;
            zero_back = zero_back || (zero_on && next.zero_back);
            zero_on = zero_on && next.zero_on;
            if (next.back >= 0) back = std::max(back, on + next.back);
            on = next.on < 0 ? -1 : on + next.on;
        }
        void or_else(const Far& other) {
            zero_on = zero_on || other.zero_on;
            zero_back = zero_back || other.zero_back;
            on = std::max(on, other.on);
            back = std::max(back, other.back);
        }
    };
    static Far furthest(Block* b, const Local* l, int way) {
        Far all;
        auto also = [&](Expr* e) { all.then(furthest(e, l, way)); };
        for (Stmt* s : b->stmts) {
            if (s->kind == StmtKind::while_ || s->kind == StmtKind::for_) {
                // A continue in a nested loop's header still targets the outer loop.
                // Steps anywhere in the nested loop are already ruled out by counts().
                each_child_of(s, also, [](Block*) {});
                continue;
            }
            each_child_of(s, [&](Expr* e) {
                Far part = furthest(e, l, way);
                if (e == s->else_) part.or_else(Far{});
                all.then(part);
            }, [&](Block* c) {
                // A `let ... else`'s, which leaves.
                Far other = furthest(c, l, way);
                other.or_else(Far{});
                all.then(other);
            });
            if (s->kind == StmtKind::assign && is_name_of(s->target, l)) all.then({std::max<std::int64_t>(step(s, l) * way, 0), -1});
            if (s->kind == StmtKind::continue_) all.then({-1, 0});
            if (s->kind == StmtKind::break_ || s->kind == StmtKind::return_ || s->kind == StmtKind::fail) all.then({-1, -1});
        }
        if (b->tail) also(b->tail);
        return all;
    }
    static Far furthest(Expr* e, const Local* l, int way) {
        if (!e || e->kind == ExprKind::closure || e->kind == ExprKind::loop) return {};
        Far all;
        if (e->kind == ExprKind::if_) {
            all = furthest(e->cond, l, way);
            Far ways = furthest(e->block, l, way);
            ways.or_else(e->parts->else_ ? furthest(e->parts->else_, l, way) : Far{});
            all.then(ways);
            return all;
        }
        if (e->kind == ExprKind::match) {
            all = furthest(e->parts->scrutinee, l, way);
            Far ways{-1, -1};
            Far guards;
            for (const MatchArm& a : e->parts->arms) {
                // Earlier guards can run and fail before this arm is selected.
                if (a.guard) {
                    Far guard = furthest(a.guard, l, way);
                    guard.or_else(Far{});
                    guards.then(guard);
                }
                Far arm = guards;
                arm.then(furthest(a.body, l, way));
                ways.or_else(arm);
            }
            all.then(ways);
            return all;
        }
        if (e->kind == ExprKind::binary && (e->op == Op::log_and || e->op == Op::log_or || e->op == Op::coalesce)) {
            all = furthest(e->lhs, l, way);
            Far right = furthest(e->rhs, l, way);
            right.or_else(Far{});
            all.then(right);
            return all;
        }
        // A child expression may be lazy (an assertion's message, for example).
        // Count its maximum and any continues, but do not rely on a step in it.
        each_child(e, [&](Expr* c) {
            Far child = furthest(c, l, way);
            child.or_else(Far{});
            all.then(child);
        }, [&](Block* c) { all.then(furthest(c, l, way)); });
        return all;
    }
    template <class FE, class FB>
    static void each_child_of(Stmt* s, const FE& fe, const FB& fb) {
        Block one;
        Stmt* all[1] = {s};
        one.stmts = Slice<Stmt*>({all, 1});
        each_child(&one, fe, fb);
    }

    // Whether `e` is a number that stays the same while nothing changes what `reads` has.
    static bool fixed(Expr* e, std::vector<Place>& reads) {
        if (e->has_bits) return true;
        if (e->ref == Ref::const_) return true;
        switch (e->kind) {
            case ExprKind::name:
            case ExprKind::self:
            case ExprKind::field: {
                Place p;
                if (!place_of(e, p) || p.indexed) return false;
                reads.push_back(std::move(p));
                return true;
            }
            case ExprKind::binary: return fixed(e->lhs, reads) && fixed(e->rhs, reads);
            case ExprKind::unary: return fixed(e->lhs, reads);
            case ExprKind::call: {
                if (e->call == CallKind::convert) return e->args.size() == 1 && fixed(e->args[0].value, reads);
                if (e->call == CallKind::prim_method && e->callee && e->callee->lhs) {
                    for (const Arg& a : e->args) {
                        if (!fixed(a.value, reads)) return false;
                    }
                    return fixed(e->callee->lhs, reads);
                }
                if (e->call == CallKind::builtin_method && e->bmethod == BMethod::len && e->callee && e->callee->lhs) {
                    Place p;
                    if (!place_of(e->callee->lhs, p) || p.indexed) return false;
                    p.length = true;
                    reads.push_back(std::move(p));
                    return true;
                }
                return false;
            }
            default: return false;
        }
    }
};

// ---------------------------------------------------------------------------------------------
// The program, as the functions of its C and what each calls.

struct Node {
    std::string name;
    const Item* item = nullptr;            // a function of the program's, or a C one
    const Lowered::Fn* lowered = nullptr;  // its C, for a function of the program's
    const Type* type = nullptr;            // of the glue for it
    Bits does = 0;                         // in the runtime's table, or for certain
    bool std_ = false;                     // one of the standard library's
    bool loops = false;                    // it's among functions that call each other
    bool dead = false;                     // only checked: no program calls it
    bool tries = false;                    // it, or what it calls, looks at what an atomic gave
    std::uint32_t group = 0;
    struct Edge {
        std::size_t to;
        std::string key;  // the call, as `Lowered::Fn::spots` has it
        bool to_text;
    };
    std::vector<Edge> edges;
    std::vector<Fact> facts;
};

class Graph {
public:
    Graph(const Program& program, const Sources& sources, const Names& names, const EmitOptions& options, const std::vector<Item*>& roots)
        : names_(names), options_(options), lowered_(lower(program, sources, names, options, roots)) {
        for (const RuntimeRow& r : runtime_rows()) {
            for (std::size_t i = 0; i < r.names.size();) {
                std::size_t end = std::min(r.names.find(' ', i), r.names.size());
                runtime_.emplace(r.names.substr(i, end - i), bits(r.does));
                i = end + 1;
            }
        }
        std::vector<std::pair<std::size_t, CText>> texts;
        for (const Lowered::Fn& f : lowered_.fns) {
            CText c;
            read_c(f.text, c);
            for (const CFunction& x : c.fns) {
                std::size_t n = add(x.name);
                nodes_[n].item = f.item;
                nodes_[n].lowered = &f;
                nodes_[n].std_ = is_std(f.item);
                if (x.name == f.item->c_name) {
                    nodes_[n].facts = Facts(options.wasm32).of(f.item, nodes_[n].std_);
                    // By the name it has as a C function's value too.
                    if (f.item->export_c) by_name_.emplace("cx_xc_" + std::string(f.item->export_name), n);
                    if (auto s = f.spots.find("(copy)"); s != f.spots.end()) {
                        for (const Lowered::Spot& at : s->second) {
                            nodes_[n].facts.push_back({bits("c"), at.local ? at.local->span : at.expr->span,
                                                       "this copies all of a `" + std::string(at.copied->name) + "`"});
                        }
                    }
                }
            }
            texts.emplace_back(0, std::move(c));
        }
        for (const Item* f : lowered_.c_fns) {
            std::string_view real = f->link_name.empty() ? names_.text(f->name) : f->link_name;
            std::size_t n = add(std::string(f->c_name));
            nodes_[n].item = f;
            nodes_[n].std_ = is_std(f);
            if (auto r = runtime_.find(real); r != runtime_.end()) {
                nodes_[n].does = r->second;
                nodes_[n].name = real;
                nodes_[n].item = nullptr;
            } else if (is_std(f)) {
                nodes_[n].does = bits("X");
            }
        }
        for (const Item* f : lowered_.dead) {
            std::size_t n = add(std::string(f->c_name));
            nodes_[n].item = f;
            nodes_[n].dead = true;
        }
        CText glue;
        read_c(lowered_.glue, glue);
        for (const CFunction& x : glue.fns) nodes_[add(x.name)].type = type_of(x.name);
        types_ = glue.types;
        for (const CText::Template& t : glue.templates) {
            for (const TemplateRow& r : template_rows()) {
                if (r.file == t.file) add(t.name + std::string(r.ends));
            }
        }
        for (const auto& [_, c] : texts) {
            for (const CFunction& x : c.fns) connect(by_name_.at(x.name), x.calls, glue);
        }
        for (const CFunction& x : glue.fns) {
            std::size_t n = by_name_.at(x.name);
            const Type* t = nodes_[n].type;
            if (starts(x.name, "cx_copy_") && !(t && t->shared)) nodes_[n].does |= bits("c");
            connect(n, x.calls, glue);
        }
        for (const CText::Template& t : glue.templates) {
            for (const TemplateRow& r : template_rows()) {
                if (r.file != t.file) continue;
                std::size_t n = by_name_.at(t.name + std::string(r.ends));
                nodes_[n].does = bits(r.does);
                nodes_[n].type = type_of(t.name);
                connect(n, t.compares, glue);
                if (r.drops) connect(n, t.drops, glue);
                if (r.copies) connect(n, t.copies, glue);
            }
        }
        tries_again();
        group();
    }

    const std::vector<Node>& nodes() const { return nodes_; }
    std::size_t find(const Item* f) const {
        auto it = by_name_.find(std::string(f->c_name));
        return it == by_name_.end() ? SIZE_MAX : it->second;
    }

    bool is_std(const Item* f) const {
        if (!f->module) return false;
        return f->module->builtin || (!f->module->name.parts.empty() && names_.text(f->module->name.parts[0]) == "std");
    }

    // A function's name as code writes it: `mix`, `Window.put`, `std.text.join`, `fill<String>`.
    std::string name(const Item* f) const {
        if (f->is_closure || !f->name) return "a closure";
        std::string s(names_.text(f->name));
        if (f->impl_type) s = std::string(f->impl_type->name) + "." + s;
        if (is_std(f) && !f->is_extern && !f->module->builtin) {
            std::string m;
            for (Name n : f->module->name.parts) m += std::string(names_.text(n)) + ".";
            return m + s;
        }
        std::string args;
        std::size_t outer = f->impl_type ? f->impl_type->args.size() : 0;
        for (std::size_t i = outer; i < f->type_args.size(); i++) {
            const Type* t = f->type_args[i];
            args += (args.empty() ? "" : ", ") + (t->kind == TypeKind::closure ? std::string("a closure") : std::string(t->name));
        }
        return args.empty() ? s : s + "<" + args + ">";
    }
    std::string quoted(const Item* f) const { return f->is_closure || !f->name ? "a closure" : "`" + name(f) + "`"; }

private:
    const Names& names_;
    const EmitOptions& options_;
    Lowered lowered_;
    std::vector<Node> nodes_;
    std::unordered_map<std::string, std::size_t> by_name_;
    std::unordered_map<std::string_view, Bits> runtime_;
    std::unordered_set<std::string> types_;

    // Propagate observations over the same lowered edges as other effects. This
    // includes closure calls and every implementation of a dyn method.
    void tries_again() {
        std::vector<std::vector<std::size_t>> callers(nodes_.size());
        std::vector<char> tries(nodes_.size(), 0);
        std::vector<std::size_t> work;
        for (std::size_t i = 0; i < nodes_.size(); i++) {
            for (const Node::Edge& e : nodes_[i].edges) callers[e.to].push_back(i);
            if (nodes_[i].lowered && nodes_[i].item && Facts::observes(nodes_[i].item->body)) {
                tries[i] = 1;
                work.push_back(i);
            }
        }
        while (!work.empty()) {
            std::size_t n = work.back();
            work.pop_back();
            for (std::size_t c : callers[n]) {
                if (!tries[c]) {
                    tries[c] = 1;
                    work.push_back(c);
                }
            }
        }
        for (std::size_t i = 0; i < nodes_.size(); i++) nodes_[i].tries = tries[i];
        for (Node& n : nodes_) {
            for (Fact& f : n.facts) {
                if (f.does != bits("U")) continue;
                std::size_t next = f.next ? find(f.next) : SIZE_MAX;
                bool shared = next != SIZE_MAX && tries[next];
                for (const Node::Edge& edge : n.edges) {
                    if (!tries[edge.to]) continue;
                    auto it = n.lowered->spots.find(edge.key);
                    if (it == n.lowered->spots.end() || it->second.empty()) {
                        shared = true;  // no location to rule out a call inside this loop
                        break;
                    }
                    for (const Lowered::Spot& spot : it->second) {
                        Span at = spot.expr ? spot.expr->span : spot.local ? spot.local->span : spot.stmt ? spot.stmt->span : f.repeated;
                        if (at.file == f.repeated.file && at.begin >= f.repeated.begin && at.end <= f.repeated.end) shared = true;
                    }
                    if (shared) break;
                }
                if (shared) {
                    f.does = bits("A");
                    f.what = kTriesAgain;
                }
            }
        }
    }

    std::size_t add(const std::string& name) {
        auto [it, fresh] = by_name_.try_emplace(name, nodes_.size());
        if (fresh) {
            nodes_.emplace_back();
            nodes_.back().name = name;
        }
        return it->second;
    }

    // The type a glue function is for: `cx_drop_list_i32`'s is `List<i32>`.
    const Type* type_of(const std::string& name) const {
        for (std::size_t i = 0; i < name.size(); i = std::min(name.find('_', i + 1), name.size())) {
            if (i == 0) continue;
            auto it = lowered_.types.find(name.substr(i + 1));
            if (it != lowered_.types.end()) return it->second;
        }
        return nullptr;
    }

    // The function of an interface that slot `k` of a `dyn`'s table is.
    const Item* interface_member(const std::string& dyn, std::size_t k) const {
        auto t = lowered_.types.find(dyn.size() > 3 ? dyn.substr(3) : dyn);
        if (k < 2 || t == lowered_.types.end() || t->second->kind != TypeKind::dyn || !t->second->item) return nullptr;
        for (const Item* m : t->second->item->members) {
            if (m->kind == ItemKind::fn && k-- == 2) return m;
        }
        return nullptr;
    }

    // `(T)(x)` in C, rather than a call of what `(f)` is.
    bool is_cast(const std::string& group) const {
        if (group.size() < 3 || group.front() != '(' || group.back() != ')') return false;
        std::string_view s = std::string_view(group).substr(1, group.size() - 2);
        if (s.empty()) return false;
        if (s.back() == '*' && (word_char(s[0]) || s.size() == 1)) return true;
        for (std::string_view word : {"const ", "struct ", "unsigned ", "volatile "}) {
            if (starts(s, word)) return true;
        }
        for (char c : s) {
            if (!word_char(c)) return false;
        }
        static const std::unordered_set<std::string_view> basic = {
            "void", "char", "int", "short", "long", "float", "double", "cx_i8", "cx_i16", "cx_i32", "cx_i64", "cx_u8", "cx_u16",
            "cx_u32", "cx_u64", "cx_u128", "cx_i128", "cx_usize", "cx_bool", "cx_char", "cx_rune", "cx_f32", "cx_f64", "cx_str", "cx_String",
            "cx_isize", "__int128", "cx_handle", "cx_hasher", "cx_skey", "cx_Sender", "cx_Receiver", "cx_Thread", "cx_Library", "cx_Arena",
            "cx_StringList", "cx_spec", "cx_jtnode", "cx_jtable", "cx_ohead"};
        // `cx_f32x8` and the others.
        bool lanes = starts(s, "cx_") && s.size() > 6 && s.size() < 12 && s.find('x', 5) != std::string_view::npos;
        for (std::size_t i = 4; lanes && i < s.size(); i++) lanes = s[i] == 'x' || (s[i] >= '0' && s[i] <= '9');
        return basic.count(s) != 0 || types_.count(std::string(s)) != 0 || lanes;
    }

    void connect(std::size_t from, const std::vector<Call>& calls, const CText& glue) {
        auto edge = [&](std::size_t to, const Call& c) {
            for (const Node::Edge& e : nodes_[from].edges) {
                if (e.to == to && e.key == c.name && e.to_text == c.to_text) return;
            }
            nodes_[from].edges.push_back({to, c.name, c.to_text});
        };
        auto unknown = [&](const Call& c, const std::string& name) {
            std::size_t n = add(name);
            nodes_[n].does |= bits("X");
            edge(n, c);
        };
        for (const Call& c : calls) {
            if (!c.given.empty()) {
                // A function given to a function of the runtime's or to a C one can be called by it.
                auto g = by_name_.find(c.given);
                if (g == by_name_.end() || (!nodes_[g->second].lowered && !nodes_[g->second].type)) continue;
                if (c.name == "cx_queue_new") continue;  // it keeps the drop for the receiver's
                auto by = by_name_.find(c.name);
                bool ours = by != by_name_.end() && (nodes_[by->second].lowered || nodes_[by->second].type);
                if (!ours && c.name[0] != '(') edge(g->second, c);
                continue;
            }
            if (!c.name.empty() && c.name[0] == '-') {
                // A `dyn`'s: any of the program's types' that is made one.
                std::string slot = c.name.substr(6);
                std::size_t k = slot == "drop" ? 0 : slot == "copy" ? 1 : 2 + std::stoul(slot.substr(1));
                if (c.on.empty()) unknown(c, "a function of a `dyn`");
                // A library is given `dyn`s made by a program that isn't here.
                if (options_.library) {
                    std::string name = "a function of a `dyn`";
                    const Item* member = interface_member(c.on, k);
                    if (member) name += " " + std::string(c.on) + " " + std::to_string(k);
                    unknown(c, name);
                    nodes_[by_name_.at(name)].item = member;
                }
                if (auto t = glue.tables.find(c.on); t != glue.tables.end()) {
                    for (const std::vector<std::string>& table : t->second) {
                        if (k < table.size()) edge(add(table[k]), c);
                    }
                }
                continue;
            }
            if (c.name[0] == '(' || c.name[0] == '[') {
                if (is_cast(c.name)) continue;
                auto is = by_name_.find(c.on);
                if (!c.on.empty() && is != by_name_.end()) edge(is->second, c);
                else unknown(c, "a function value");
                continue;
            }
            auto g = by_name_.find(c.name);
            if (g != by_name_.end()) {
                edge(g->second, c);
                continue;
            }
            if (is_cast("(" + c.name + ")")) continue;
            auto r = runtime_.find(std::string_view(c.name));
            std::size_t n = add(c.name);
            nodes_[n].does |= r == runtime_.end() ? bits("X") : r->second;
            edge(n, c);
        }
    }

    // Puts functions that can come back to themselves in groups (Tarjan's algorithm).
    void group() {
        std::vector<std::uint32_t> index(nodes_.size(), 0), low(nodes_.size(), 0);
        std::vector<char> on(nodes_.size(), 0);
        std::vector<std::size_t> stack;
        std::uint32_t next = 1, groups = 1;
        struct Frame {
            std::size_t node, edge;
        };
        for (std::size_t root = 0; root < nodes_.size(); root++) {
            if (index[root]) continue;
            std::vector<Frame> work{{root, 0}};
            while (!work.empty()) {
                auto& [v, e] = work.back();
                if (e == 0) {
                    index[v] = low[v] = next++;
                    stack.push_back(v);
                    on[v] = 1;
                }
                bool deeper = false;
                while (e < nodes_[v].edges.size()) {
                    std::size_t w = nodes_[v].edges[e++].to;
                    if (!index[w]) {
                        work.push_back({w, 0});
                        deeper = true;
                        break;
                    }
                    if (on[w]) low[v] = std::min(low[v], index[w]);
                }
                if (deeper) continue;
                std::size_t done = v;
                if (low[done] == index[done]) {
                    std::size_t w, size = 0;
                    std::vector<std::size_t> members;
                    do {
                        w = stack.back();
                        stack.pop_back();
                        on[w] = 0;
                        nodes_[w].group = groups;
                        members.push_back(w);
                        size++;
                    } while (w != done);
                    groups++;
                    for (std::size_t m : members) {
                        nodes_[m].loops = size > 1;
                        for (const Node::Edge& x : nodes_[m].edges) nodes_[m].loops = nodes_[m].loops || x.to == m;
                    }
                }
                work.pop_back();
                if (!work.empty()) low[work.back().node] = std::min(low[work.back().node], low[done]);
            }
        }
    }
};

// ---------------------------------------------------------------------------------------------
// Checking.

// The contracts that hold for `f`: its own, and those it has in the interface it implements.
struct Said {
    std::uint16_t own = 0;
    std::uint16_t all = 0;
};
Said said_for(const Item* f, const Names& names) {
    Said said;
    said.own = said.all = (f->origin ? f->origin : f)->contracts;
    for (const Item* i = f->interface_item; i; i = i->origin) {
        for (const Item* m : i->members) {
            if (m->kind == ItemKind::fn && names.text(m->name) == names.text(f->name)) said.all |= m->contracts;
        }
    }
    return said;
}

// What a call comes to without going through a function the program wrote.
struct Beyond {
    struct Way {
        std::vector<std::size_t> nodes;  // to what does it, from the call
        const Fact* fact = nullptr;      // when that's something in a function of std's
    };
    std::map<int, Way> ways;  // the first way to each thing, by its place in `kWords`
    struct Back {
        std::size_t node;
        bool to_text;
        std::vector<std::size_t> way;
    };
    std::vector<Back> back;  // the program's own functions it goes on to
};

class Check {
public:
    Check(const Graph& graph, const Names& names, std::uint16_t contract) : graph_(graph), names_(names), contract_(contract), no_(refused(contract)) {}

    struct Step {
        std::size_t node;
        bool to_text;
        std::size_t from;                // the step before
        std::string key;                 // its call there
        std::vector<std::size_t> way;    // what's between, such as a function of std's
    };
    struct Found {
        std::size_t step;
        std::string key;             // the call, or "" for a fact
        const Fact* fact = nullptr;  // in the function itself
        int what = 0;                // the word for it, by its place in `kWords`
        Beyond::Way way;             // from what's called to what does it
    };

    std::vector<Step> steps;
    // Whether it comes to a closure in a generic function's definition, which the checker makes an
    // instance for and no program calls.
    bool dead = false;

    std::vector<Found> run(std::size_t root) {
        steps.clear();
        dead = false;
        beyond_.clear();
        std::vector<Found> out;
        std::unordered_set<std::size_t> seen;
        auto go = [&](std::size_t node, bool to_text, std::size_t from, const std::string& key, std::vector<std::size_t> way) {
            if (!seen.insert(node * 2 + to_text).second) return;
            // One with the same contract is checked on its own.
            const Item* f = graph_.nodes()[node].item;
            if (!steps.empty() && f && !f->is_closure) {
                if (covers(said_for(f, names_).all, contract_)) return;
            }
            steps.push_back({node, to_text, from, key, std::move(way)});
        };
        go(root, false, 0, "", {});
        for (std::size_t i = 0; i < steps.size(); i++) {
            const Node& n = graph_.nodes()[steps[i].node];
            for (const Fact& f : n.facts) {
                if (f.does & no_) out.push_back({i, "", &f, first_of(f.does & no_), {}});
            }
            for (const Node::Edge& e : n.edges) {
                bool to_text = steps[i].to_text || e.to_text;
                const Node& m = graph_.nodes()[e.to];
                dead = dead || m.dead;
                if (n.loops && m.group == n.group) {
                    if (Bits again = comes_back(n)) out.push_back({i, e.key, nullptr, first_of(again), {{e.to}}});
                }
                if (own(m)) {
                    go(e.to, to_text, i, e.key, {});
                    continue;
                }
                const Beyond& b = beyond(e.to, to_text);
                if (!b.ways.empty()) {
                    Bits all = 0;
                    for (const auto& [what, _] : b.ways) all |= Bits{1} << what;
                    int what = first_of(all);
                    out.push_back({i, e.key, nullptr, what, b.ways.at(what)});
                }
                for (const Beyond::Back& back : b.back) go(back.node, back.to_text, i, e.key, back.way);
            }
        }
        return out;
    }

    static bool own(const Node& n) { return n.lowered && !n.std_; }

    // What this contract refuses of what `n` does itself.
    Bits does(const Node& n, bool to_text) const {
        if (n.item && n.item->is_extern) {
            // A C function: what's assumed of it, and nothing else, is known.
            std::uint16_t a = n.item->assumes;
            Bits b = covers(a, contract_) ? 0 : bits("X");
            if (a & (ct_copies | ct_copies_on_device | ct_reads_back | ct_transfers)) {
                if (contract_ == ct_no_hidden_copies) b = 0;
                if (a & ct_copies) b |= bits("c");
                if (a & ct_copies_on_device) b |= bits("D");
                if (a & ct_reads_back) b |= bits("B");
                if (a & ct_transfers) b |= bits("V");
                if (b & no_ & ~bits("X")) b &= ~bits("X");  // what's said of it is more than what isn't
            }
            return b & no_;
        }
        // One of an interface whose functions have the contract, which whoever makes a `dyn` of it checks.
        if (n.item && !n.lowered && n.item->contracts && covers(n.item->contracts, contract_)) return 0;
        Bits b = n.does;
        if (to_text && (starts(n.name, "cx_print_") || starts(n.name, "cx_format_"))) b &= ~bits("tw");
        return b & no_;
    }

private:
    // What this contract refuses of a function that comes back to itself. One that looks at an atomic
    // may be trying again until it works, as a loop would. A drop or a copy goes through what a value
    // has, and only a function it calls on the way can try again.
    Bits comes_back(const Node& n) const {
        if (no_ & bits("Q")) return bits("Q");
        return n.tries && n.lowered ? no_ & bits("A") : 0;
    }

    const Graph& graph_;
    const Names& names_;
    std::uint16_t contract_;
    Bits no_;
    std::unordered_map<std::size_t, Beyond> beyond_;

    const Beyond& beyond(std::size_t first, bool first_to_text) {
        auto [it, fresh] = beyond_.try_emplace(first * 2 + first_to_text);
        Beyond& b = it->second;
        if (!fresh) return b;
        struct Seen {
            std::size_t node;
            bool to_text;
            std::size_t from;
        };
        std::vector<Seen> work{{first, first_to_text, SIZE_MAX}};
        std::unordered_set<std::size_t> seen{first * 2 + first_to_text};
        auto way = [&](std::size_t i) {
            std::vector<std::size_t> w;
            for (; i != SIZE_MAX; i = work[i].from) w.push_back(work[i].node);
            std::reverse(w.begin(), w.end());
            return w;
        };
        for (std::size_t i = 0; i < work.size(); i++) {
            auto [at, to_text, from] = work[i];
            const Node& n = graph_.nodes()[at];
            dead = dead || n.dead;
            Bits d = does(n, to_text);
            // Glue that comes back to itself goes as deep as the value does.
            if (n.loops) d |= comes_back(n);
            auto add = [&](Bits does, const Fact* fact) {
                for (int k = 0; k < kLetters; k++) {
                    if ((does & (Bits{1} << k)) && !b.ways.count(k)) b.ways[k] = {way(i), fact};
                }
            };
            add(d, nullptr);
            for (const Fact& f : n.facts) add(f.does & no_, &f);
            for (const Node::Edge& e : n.edges) {
                bool text = to_text || e.to_text;
                if (!seen.insert(e.to * 2 + text).second) continue;
                if (own(graph_.nodes()[e.to])) b.back.push_back({e.to, text, way(i)});
                else work.push_back({e.to, text, i});
            }
        }
        return b;
    }
};

// `.copy()` and the like, where the code says it copies.
bool says_copy(const Lowered::Spot& s) {
    const Expr* e = s.expr;
    if (!e || e->kind != ExprKind::call) return false;
    return e->bmethod == BMethod::copy || e->bmethod == BMethod::to_list || e->bmethod == BMethod::to_bytes;
}

Span span_of(const Lowered::Spot& s, Span otherwise) {
    return s.expr ? s.expr->span : s.local ? s.local->span : s.stmt ? s.stmt->span : otherwise;
}

}  // namespace

std::string_view contract_name(int bit) { return kNames[bit]; }

std::uint16_t contract_named(std::string_view name, int count) {
    for (int i = 0; i < count; i++) {
        if (kNames[i] == name) return static_cast<std::uint16_t>(1u << i);
    }
    return 0;
}

bool limits_function(std::string_view a) { return contract_named(a) || a == "assume" || a == "deterministic" || a == "effects"; }

std::vector<std::string> c_calls(std::string_view c) {
    std::vector<std::string_view> t = tokens(c);
    std::vector<std::string> out;
    std::unordered_set<std::string> seen;
    Reader(t, 0, t.size()).each([&](Call&& x, std::size_t) {
        if (x.given.empty() && seen.insert(x.name).second) out.push_back(std::move(x.name));
    });
    return out;
}

void check_contracts(const Program& program, const Sources& sources, const Names& names, const EmitOptions& options, Diagnostics& diags) {
    std::vector<Item*> roots;
    for (Item* f : program.fns) {
        if (!f->is_closure && f->body && said_for(f, names).all) roots.push_back(f);
    }
    if (roots.empty()) return;
    Graph graph(program, sources, names, options, roots);
    // The same place breaks a contract once, however many functions come to it.
    std::unordered_set<std::string> told;
    std::set<std::pair<std::uint32_t, int>> rounds;
    for (int bit = 0; bit < kContracts; bit++) {
        auto contract = static_cast<std::uint16_t>(1u << bit);
        for (const Item* root : roots) {
            Said said = said_for(root, names);
            if (!(said.all & contract)) continue;
            std::size_t at = graph.find(root);
            if (at == SIZE_MAX) continue;
            Check check(graph, names, contract);
            std::vector<Check::Found> found = check.run(at);
            if (check.dead) continue;
            // Of several things at one place, the most telling is said.
            std::stable_sort(found.begin(), found.end(), [](const Check::Found& a, const Check::Found& b) {
                auto rank = [](const Check::Found& f) { return kOrder.find(kWords[f.what].letter); };
                return a.step != b.step ? a.step < b.step : rank(a) < rank(b);
            });
            for (const Check::Found& f : found) {
                const Check::Step& step = check.steps[f.step];
                const Node& n = graph.nodes()[step.node];
                Span fallback = n.item->name ? n.item->name_span : n.item->span;
                std::vector<Lowered::Spot> spots;
                if (!f.fact) {
                    auto s = n.lowered->spots.find(f.key);
                    if (s != n.lowered->spots.end()) spots = s->second;
                    if (spots.empty()) spots.push_back({});
                }
                const Word& w = kWords[f.what];
                std::string ends = ", and " + graph.quoted(root) + " is `@" + std::string(kNames[bit]) + "`" + (said.own & contract ? "" : " in its interface");
                // Who does it, when that's not the program: a function of std's, a drop, a C function.
                const Node* last = f.fact ? nullptr : &graph.nodes()[f.way.nodes.back()];
                const Node* first = f.fact ? nullptr : &graph.nodes()[f.way.nodes.front()];
                auto subject = [&](const Lowered::Spot& s) -> std::string {
                    std::string t = first->type ? "`" + std::string(first->type->name) + "`" : "";
                    if (first->name == "cx_drop_String" || first->name == "cx_copy_String" || first->name == "cx_copy_String_fast") t = "`String`";
                    // A list that a loop empties on each pass gives its memory to the next one, when it's not too much.
                    if (starts(first->name, "cx_drop_") || starts(first->name, "cx_keep")) {
                        if (s.local && s.local->name) {
                            return "dropping `" + std::string(names.text(s.local->name)) + "`, a `" + std::string(s.local->type->name) + "`,";
                        }
                        return t.empty() ? "what's dropped here" : "dropping a " + t;
                    }
                    if (starts(first->name, "->") || first->name.find("_vtab_") != std::string::npos) return "what this `dyn` holds";
                    if (first->item && !first->item->is_extern) return graph.quoted(first->item);
                    if (starts(first->name, "cx_copy_") && !t.empty()) return "copying a " + t;
                    if (starts(first->name, "cx_show_") && !t.empty()) return "showing a " + t;
                    return "this";
                };
                // Functions that call each other are told of once.
                bool round = (w.letter == 'Q' || w.letter == 'A') && first && Check::own(*first);
                if (round && !rounds.insert({n.group, bit}).second) continue;
                std::unordered_set<std::uint64_t> places;
                for (const Lowered::Spot& s : f.fact ? std::vector<Lowered::Spot>{{}} : spots) {
                    if (w.letter == 'c' && f.step == 0 && !f.fact && says_copy(s)) continue;
                    Span span = f.fact ? f.fact->at : span_of(s, fallback);
                    if (!places.insert((static_cast<std::uint64_t>(span.begin) << 32) | span.end).second) continue;
                    std::string key = std::to_string(bit) + ":" + std::to_string(span.file) + ":" + std::to_string(span.begin) + ":" + std::to_string(span.end);
                    if (!told.insert(key).second) continue;
                    std::string what;
                    const Item* c_fn = last && last->item && last->item->is_extern ? last->item : nullptr;
                    if (w.letter == 'X' && c_fn) {
                        what = "nothing says that the C function " + graph.quoted(c_fn) + (first->item == c_fn ? "" : ", which this comes to,") +
                               (contract == ct_no_hidden_copies ? " copies nothing" : " is `" + std::string(kNames[bit]) + "`");
                    } else if (w.letter == 'X' && last && last->name == "a function value") {
                        what = "this calls a function value, so what it does isn't known";
                    } else if (w.letter == 'X' && last && starts(last->name, "a function of a `dyn`")) {
                        what = "a program that opens this library can pass any `dyn`, so what this calls isn't known";
                    } else if (round) {
                        what = first->item == n.item ? graph.quoted(n.item) + " calls itself here"
                                                     : graph.quoted(first->item) + " can come back to " + graph.quoted(n.item);
                        if (w.letter == 'A') what += ", which may be trying an atomic again until it works, with no bound on how often";
                    } else if (f.fact) {
                        what = f.fact->what;
                    } else {
                        what = subject(s) + " can " + std::string(w.does);
                        if (contract == ct_no_blocking && (w.letter == 'a' || w.letter == 'f')) what += ", which can wait for the allocator's lock";
                    }
                    diags.error(span, what + ends);
                    // From the function with the contract to the one that breaks it.
                    std::vector<std::size_t> path;
                    for (std::size_t i = f.step; i != 0; i = check.steps[i].from) path.push_back(i);
                    constexpr std::size_t kSteps = 8;
                    for (std::size_t k = path.size(); k-- > 0;) {
                        if (path.size() - k > kSteps && k > 0) continue;
                        const Check::Step& to = check.steps[path[k]];
                        const Node& from = graph.nodes()[check.steps[to.from].node];
                        const Item* who = from.item;
                        Span call = who->name ? who->name_span : who->span;
                        if (auto x = from.lowered->spots.find(to.key); x != from.lowered->spots.end()) call = span_of(x->second.front(), call);
                        std::string through;
                        for (std::size_t m : to.way) {
                            const Node& v = graph.nodes()[m];
                            if (v.item && v.lowered) through = ", through " + graph.quoted(v.item);
                            else if (starts(v.name, "cx_drop_") && v.type) through = ", by dropping a `" + std::string(v.type->name) + "`";
                            else if (v.name.find("_vtab_") != std::string::npos) through = ", through a `dyn`";
                            if (!through.empty()) break;
                        }
                        std::string more = path.size() > kSteps && k == 0 ? " (after " + std::to_string(path.size() - kSteps) + " more calls)" : "";
                        diags.note(call, graph.quoted(who) + " calls " + graph.quoted(graph.nodes()[to.node].item) + " here" + through + more);
                    }
                    if (w.letter == 'X' && c_fn) {
                        diags.note(c_fn->name_span, "if that's true of it, say so and why on its declaration: `@assume(" + std::string(kNames[bit]) + ", reason: \"...\")`");
                    } else if (!w.instead.empty()) {
                        diags.note(span, "instead, " + std::string(w.instead));
                    }
                }
            }
        }
    }
}

// ---------------------------------------------------------------------------------------------
// Reports.

namespace {

std::string json_text(std::string_view s) {
    std::string out = "\"";
    for (char c : s) {
        if (c == '"' || c == '\\') out += '\\';
        if (static_cast<unsigned char>(c) < 0x20) {
            char buf[8];
            std::snprintf(buf, sizeof buf, "\\u%04x", c);
            out += buf;
        } else {
            out += c;
        }
    }
    return out + "\"";
}

}  // namespace

std::string list_contracts(const Program& program, const Sources& sources, const Names& names, const EmitOptions& options, bool json) {
    const Module* main = program.modules.back();
    // In the order they're written, a generic function's instances as one.
    std::vector<const Item*> written;
    std::unordered_map<const Item*, std::vector<Item*>> made;
    auto add = [&](const Item* f) {
        if (f->kind == ItemKind::fn && !f->is_extern && f->body) {
            written.push_back(f);
            made[f];
        }
    };
    for (const Item* it : main->items) {
        add(it);
        if (it->kind == ItemKind::impl) {
            for (const Item* m : it->members) add(m);
        }
    }
    std::vector<Item*> roots;
    for (Item* f : program.fns) {
        auto r = made.find(f->origin ? f->origin : f);
        if (r == made.end()) continue;
        r->second.push_back(f);
        roots.push_back(f);
    }
    Graph graph(program, sources, names, options, roots);
    auto place = [&](Span s) {
        auto [line, col] = sources.file(s.file).position(s.begin);
        (void)col;
        return std::pair<std::string, std::size_t>(sources.file(s.file).path, line);
    };
    std::string out;
    for (const Item* f : written) {
        // Everything it comes to, by the letters, with a shortest way there.
        std::map<int, std::string> through;
        std::vector<const Item*> assumed, unknown;
        for (const Item* instance : made[f]) {
            struct Seen {
                std::size_t node;
                bool to_text;
                std::size_t from;
            };
            std::size_t first = graph.find(instance);
            if (first == SIZE_MAX) continue;
            std::vector<Seen> work{{first, false, SIZE_MAX}};
            std::unordered_set<std::size_t> seen{first * 2};
            for (std::size_t i = 0; i < work.size(); i++) {
                auto [at, to_text, from] = work[i];
                const Node& n = graph.nodes()[at];
                Bits d = n.does;
                if (to_text && (starts(n.name, "cx_print_") || starts(n.name, "cx_format_"))) d &= ~bits("tw");
                if (n.loops) d |= bits(n.tries && n.lowered ? "QA" : "Q");
                for (const Fact& x : n.facts) d |= x.does;
                if (n.item && n.item->is_extern) {
                    auto& list = n.item->assumes ? assumed : unknown;
                    if (std::find(list.begin(), list.end(), n.item) == list.end()) list.push_back(n.item);
                    if (!n.item->assumes) d |= bits("X");
                    if (n.item->assumes & ct_copies) d |= bits("c");
                    if (n.item->assumes & ct_copies_on_device) d |= bits("D");
                    if (n.item->assumes & ct_reads_back) d |= bits("B");
                    if (n.item->assumes & ct_transfers) d |= bits("V");
                }
                for (int b = 0; b < kLetters; b++) {
                    if (!(d & (Bits{1} << b)) || through.count(b)) continue;
                    std::string way;
                    for (std::size_t k = i; k != SIZE_MAX && work[k].from != SIZE_MAX; k = work[k].from) {
                        const Node& v = graph.nodes()[work[k].node];
                        if (!v.item && b == 0 && k == i) way = v.name;
                        if (!v.item) continue;
                        std::string name = graph.name(v.item);
                        if (v.std_ && !way.empty() && way.rfind("std.", 0) == 0) way = name;
                        else way = name + (way.empty() ? "" : " > " + way);
                    }
                    through[b] = way;
                }
                for (const Node::Edge& e : n.edges) {
                    bool text = to_text || e.to_text;
                    if (seen.insert(e.to * 2 + text).second) work.push_back({e.to, text, i});
                }
            }
        }
        std::vector<std::string> checked;
        std::uint16_t said = made[f].empty() ? 0 : said_for(made[f][0], names).all;
        for (int b = 0; b < kContracts; b++) {
            if (said & (1u << b)) checked.push_back(std::string(kNames[b]));
        }
        auto says = [&](const Item* c) {
            std::vector<std::string> s;
            for (int b = 0; b < kAssumptions; b++) {
                if (c->assumes & (1u << b)) s.push_back(std::string(kNames[b]));
            }
            return s;
        };
        auto join = [](const std::vector<std::string>& all) {
            std::string s;
            for (const std::string& x : all) s += (s.empty() ? "" : ", ") + x;
            return s;
        };
        // What the system and its drivers do with a call isn't the compiler's to know.
        std::vector<std::string> system;
        if (through.count(kLetters - 1)) system.push_back("what the system does when it's asked for something");
        for (const Item* c : assumed) system.push_back("what `" + graph.name(c) + "` does, and how long it takes");
        for (const Item* c : unknown) system.push_back("what `" + graph.name(c) + "` does, and how long it takes");
        if (json) {
            out += "{\"function\":" + json_text(graph.name(f)) + ",\"line\":" + std::to_string(place(f->name_span).second) +
                   ",\"known\":" + (made[f].empty() ? "false" : "true") + ",\"can\":[";
            bool more = false;
            for (const auto& [b, way] : through) {
                out += std::string(more ? "," : "") + "{\"what\":" + json_text(kWords[b].name) + ",\"through\":" + json_text(way) + "}";
                more = true;
            }
            out += "],\"checked\":[";
            for (std::size_t i = 0; i < checked.size(); i++) out += (i ? "," : "") + json_text(checked[i]);
            out += "],\"assumed\":[";
            for (std::size_t i = 0; i < assumed.size(); i++) {
                auto [file, line] = place(assumed[i]->name_span);
                out += std::string(i ? "," : "") + "{\"function\":" + json_text(graph.name(assumed[i])) + ",\"says\":" +
                       json_text(join(says(assumed[i]))) + ",\"reason\":" + json_text(assumed[i]->assume_reason) + ",\"file\":" + json_text(file) +
                       ",\"line\":" + std::to_string(line) + "}";
            }
            out += "],\"not_checked\":[";
            for (std::size_t i = 0; i < system.size(); i++) out += (i ? "," : "") + json_text(system[i]);
            out += "]}\n";
            continue;
        }
        out += graph.name(f) + "\n";
        if (made[f].empty()) {
            out += "    not known: it's generic, and nothing here uses it\n";
            continue;
        }
        std::string can;
        for (const auto& [b, way] : through) can += "    can " + std::string(kWords[b].does) + (way.empty() ? "" : ", through " + way) + "\n";
        out += can.empty() ? "    only works things out\n" : can;
        if (!checked.empty()) out += "    checked: " + join(checked) + "\n";
        for (const Item* c : assumed) {
            auto [file, line] = place(c->name_span);
            std::size_t slash = file.find_last_of("/\\");
            out += "    assumed: `" + graph.name(c) + "` is " + join(says(c)) + ": " + std::string(c->assume_reason) + " (" +
                   (slash == std::string::npos ? file : file.substr(slash + 1)) + ":" + std::to_string(line) + ")\n";
        }
        for (const std::string& s : system) out += "    not checked: " + s + "\n";
    }
    return out;
}

std::string list_runtime() {
    std::string out;
    auto line = [&](std::string_view name, std::string_view does) {
        out += std::string(name) + ":";
        for (const Word& w : kWords) {
            if (does.find(w.letter) != std::string_view::npos) out += " " + std::string(w.name);
        }
        out += "\n";
    };
    for (const RuntimeRow& r : runtime_rows()) {
        for (std::size_t i = 0; i < r.names.size();) {
            std::size_t end = std::min(r.names.find(' ', i), r.names.size());
            line(r.names.substr(i, end - i), r.does);
            i = end + 1;
        }
    }
    for (const TemplateRow& r : template_rows()) line(std::string(r.file) + (r.ends.empty() ? "" : " ") + std::string(r.ends), r.does);
    return out;
}

}  // namespace calx
