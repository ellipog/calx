#include "lexer.h"

#include <cstdint>
#include <cstdio>
#include <cstring>
#include <string>

namespace calx {

const char* tok_text(Tok t) {
    switch (t) {
        case Tok::eof: return "end of file";
        case Tok::newline: return "end of line";
        case Tok::doc_comment: return "doc comment";
        case Tok::ident: return "identifier";
        case Tok::int_lit: return "integer literal";
        case Tok::float_lit: return "float literal";
        case Tok::char_lit: return "character literal";
        case Tok::string_lit: return "string literal";
#define X(name, text) \
    case Tok::name: return "`" text "`";
            CALX_KEYWORDS(X) CALX_PUNCT(X)
#undef X
    }
    return "token";
}

namespace {

// Fast length + first-char keyword lookup (replaces 37-way linear scan on every identifier).
Tok lookup_keyword(std::string_view s) {
    switch (s.size()) {
        case 2:
            if (s == "if") return Tok::kw_if;
            if (s == "in") return Tok::kw_in;
            if (s == "fn") return Tok::kw_fn;
            if (s == "or") return Tok::kw_or;
            return Tok::ident;
        case 3:
            switch (s[0]) {
                case 'a': return s == "and" ? Tok::kw_and : Tok::ident;
                case 'd': return s == "dyn" ? Tok::kw_dyn : Tok::ident;
                case 'f': return s == "for" ? Tok::kw_for : Tok::ident;
                case 'l': return s == "let" ? Tok::kw_let : Tok::ident;
                case 'm': return s == "mut" ? Tok::kw_mut : Tok::ident;
                case 'n': return s == "not" ? Tok::kw_not : Tok::ident;
                case 'o': return s == "own" ? Tok::kw_own : Tok::ident;
                case 'p': return s == "pub" ? Tok::kw_pub : Tok::ident;
                case 't': return s == "try" ? Tok::kw_try : Tok::ident;
                case 'v': return s == "var" ? Tok::kw_var : Tok::ident;
                default: return Tok::ident;
            }
        case 4:
            switch (s[0]) {
                case 'e':
                    if (s == "else") return Tok::kw_else;
                    if (s == "enum") return Tok::kw_enum;
                    return Tok::ident;
                case 'f': return s == "fail" ? Tok::kw_fail : Tok::ident;
                case 'i': return s == "impl" ? Tok::kw_impl : Tok::ident;
                case 'l': return s == "loop" ? Tok::kw_loop : Tok::ident;
                case 'n': return s == "none" ? Tok::kw_none : Tok::ident;
                case 's': return s == "self" ? Tok::kw_self : Tok::ident;
                case 't':
                    if (s == "true") return Tok::kw_true;
                    if (s == "type") return Tok::kw_type;
                    return Tok::ident;
                default: return Tok::ident;
            }
        case 5:
            switch (s[0]) {
                case 'b': return s == "break" ? Tok::kw_break : Tok::ident;
                case 'c': return s == "const" ? Tok::kw_const : Tok::ident;
                case 'f': return s == "false" ? Tok::kw_false : Tok::ident;
                case 'm': return s == "match" ? Tok::kw_match : Tok::ident;
                case 'w': return s == "while" ? Tok::kw_while : Tok::ident;
                default: return Tok::ident;
            }
        case 6:
            switch (s[0]) {
                case 'e': return s == "extern" ? Tok::kw_extern : Tok::ident;
                case 'i': return s == "import" ? Tok::kw_import : Tok::ident;
                case 'm': return s == "module" ? Tok::kw_module : Tok::ident;
                case 'r': return s == "return" ? Tok::kw_return : Tok::ident;
                case 's': return s == "struct" ? Tok::kw_struct : Tok::ident;
                case 'u': return s == "unsafe" ? Tok::kw_unsafe : Tok::ident;
                default: return Tok::ident;
            }
        case 8:
            switch (s[0]) {
                case 'c':
                    if (s == "continue") return Tok::kw_continue;
                    if (s == "checkout") return Tok::kw_checkout;
                    return Tok::ident;
                case 'p': return s == "parallel" ? Tok::kw_parallel : Tok::ident;
                default: return Tok::ident;
            }
        case 9:
            return s == "interface" ? Tok::kw_interface : Tok::ident;
        default:
            return Tok::ident;
    }
}

bool is_ident_start(char c) { return (c >= 'a' && c <= 'z') || (c >= 'A' && c <= 'Z') || c == '_'; }
bool is_ident_char(char c) { return is_ident_start(c) || (c >= '0' && c <= '9'); }
bool is_digit(char c) { return c >= '0' && c <= '9'; }

// The first byte of `s` from `p` up to `end` that's `a`, `b` or `c`, or `end`. It looks at eight
// bytes at a time, since a raw string can be a table of hundreds of KB.
std::uint32_t find_any3(std::string_view s, std::uint32_t p, std::uint32_t end, char a, char b, char c) {
    const std::uint64_t ones = 0x0101010101010101ull, highs = 0x8080808080808080ull;
    const std::uint64_t wa = ones * static_cast<unsigned char>(a), wb = ones * static_cast<unsigned char>(b),
                        wc = ones * static_cast<unsigned char>(c);
    // Nonzero exactly when one of x's bytes is zero.
    auto zero = [&](std::uint64_t x) { return (x - ones) & ~x & highs; };
    while (p + 8 <= end) {
        std::uint64_t w;
        std::memcpy(&w, s.data() + p, 8);
        if (zero(w ^ wa) | zero(w ^ wb) | zero(w ^ wc)) break;
        p += 8;
    }
    while (p < end && s[p] != a && s[p] != b && s[p] != c) p++;
    return p;
}

int digit_value(char c) {
    if (c >= '0' && c <= '9') return c - '0';
    if (c >= 'a' && c <= 'f') return c - 'a' + 10;
    if (c >= 'A' && c <= 'F') return c - 'A' + 10;
    return 99;
}

void append_utf8(std::string& out, std::uint32_t cp) {
    if (cp < 0x80) {
        out += static_cast<char>(cp);
    } else if (cp < 0x800) {
        out += static_cast<char>(0xC0 | (cp >> 6));
        out += static_cast<char>(0x80 | (cp & 0x3F));
    } else if (cp < 0x10000) {
        out += static_cast<char>(0xE0 | (cp >> 12));
        out += static_cast<char>(0x80 | ((cp >> 6) & 0x3F));
        out += static_cast<char>(0x80 | (cp & 0x3F));
    } else {
        out += static_cast<char>(0xF0 | (cp >> 18));
        out += static_cast<char>(0x80 | ((cp >> 12) & 0x3F));
        out += static_cast<char>(0x80 | ((cp >> 6) & 0x3F));
        out += static_cast<char>(0x80 | (cp & 0x3F));
    }
}

class Lexer {
public:
    Lexer(const SourceFile& file, std::uint32_t file_id, std::uint32_t begin, std::uint32_t end, Names& names,
          Arena& arena, Diagnostics& diags, BodySkip skip = BodySkip::none)
        : src_(file.text),
          file_(file_id),
          pos_(begin),
          end_(end),
          names_(names),
          arena_(arena),
          diags_(diags),
          skip_(skip) {
        // A UTF-8 byte order mark, which some Windows editors and PowerShell 5's `-Encoding utf8`
        // write, says nothing a source file needs (CLX-206).
        if (begin == 0 && end >= 3 && has_bom(src_)) pos_ = 3;
        // What PowerShell 5's `>` writes, and Notepad as "Unicode". Nothing in it reads as Calx.
        if (begin == 0 && end >= 2 && (src_.substr(0, 2) == "\xFF\xFE" || src_.substr(0, 2) == "\xFE\xFF")) {
            diags_.error(span(0, 2), "this file is UTF-16; save it as UTF-8");
            pos_ = end_;
        }
        // A `#!` line, such as `#!/usr/bin/env calx`, which runs the file as a script, is the
        // system's, not Calx's. Its line end stays, so the lines after it keep their numbers.
        if (pos_ == 0 && end >= 2 && src_[0] == '#' && src_[1] == '!') {
            while (pos_ < end_ && src_[pos_] != '\n') pos_++;
        }
    }

    std::vector<Token> run() {
        const std::uint32_t from = pos_;
        // Room for a token every two bytes, which even a table of numbers rarely passes, so a big
        // file's tokens aren't copied as the list grows. Pages that go unused cost nothing.
        out_.reserve(skip_ != BodySkip::none ? (end_ - pos_) / 16 + 64 : (end_ - pos_) / 2 + 8);
        bool space = false;
        int block_kind = 0;  // at brace depth 1: 0 other, 1 non-generic impl, 2 generic impl / interface
        bool pending_impl = false, pending_impl_generic = false, prev_was_impl = false;
        bool pending_interface = false, pending_extern = false;
        bool in_fn = false, fn_generic = false, fn_seen_lparen = false;
        int fn_paren_depth = 0;
        int fn_name_state = 0;
        auto track_token = [&](const Token& t) {
            if (t.kind == Tok::newline) {
                if (in_fn && fn_paren_depth == 0) {
                    in_fn = false;
                    fn_name_state = 0;
                }
                if (brackets_.empty()) {
                    pending_impl = pending_impl_generic = prev_was_impl = false;
                    pending_interface = pending_extern = false;
                }
                return;
            }
            if (t.kind == Tok::lbrace) {
                if (in_fn && fn_seen_lparen && fn_paren_depth == 0 &&
                    (skip_ == BodySkip::all || !fn_generic)) {
                    std::uint32_t open_pos = t.span.begin;
                    std::uint32_t saved_pos = pos_;
                    if (skip_brace_block()) {
                        brackets_.pop_back();
                        open_at_.pop_back();
                        out_.back().span = span(open_pos, pos_);
                        out_.back().overflow = true;
                        in_fn = false;
                        fn_name_state = 0;
                        return;
                    }
                    pos_ = saved_pos;
                }
                if (brackets_.size() == 1 && brackets_[0] == '{') {
                    if (pending_impl) block_kind = pending_impl_generic ? 2 : 1;
                    else if (pending_interface) block_kind = 2;
                    else block_kind = 0;
                    pending_impl = pending_impl_generic = prev_was_impl = false;
                    pending_interface = pending_extern = false;
                }
                in_fn = false;
                fn_name_state = 0;
                return;
            }
            if (t.kind == Tok::rbrace) {
                if (brackets_.empty()) {
                    block_kind = 0;
                    in_fn = false;
                    fn_name_state = 0;
                }
                return;
            }
            if (in_fn) {
                if (t.kind == Tok::lparen) {
                    fn_paren_depth++;
                    fn_seen_lparen = true;
                    fn_name_state = 0;
                } else if (t.kind == Tok::rparen) {
                    if (fn_paren_depth > 0) fn_paren_depth--;
                    fn_name_state = 0;
                } else if (fn_name_state == 1 && t.kind == Tok::ident) {
                    fn_name_state = 2;
                } else if (fn_name_state == 2 && t.kind == Tok::lt) {
                    fn_generic = true;
                    fn_name_state = 0;
                } else {
                    fn_name_state = 0;
                }
                if (t.kind == Tok::ident) {
                    std::string_view sv = src_.substr(t.span.begin, t.span.end - t.span.begin);
                    if (sv == "Fn" || sv == "FnMut") fn_generic = true;
                }
                return;
            }
            if (brackets_.empty()) {
                if (prev_was_impl && t.kind == Tok::lt) pending_impl_generic = true;
                prev_was_impl = false;
                if (t.kind == Tok::kw_impl) {
                    pending_impl = true;
                    pending_impl_generic = false;
                    prev_was_impl = true;
                } else if (t.kind == Tok::kw_interface) {
                    pending_interface = true;
                } else if (t.kind == Tok::kw_extern) {
                    pending_extern = true;
                } else if (t.kind == Tok::kw_fn && !pending_extern) {
                    in_fn = true;
                    fn_generic = false;
                    fn_seen_lparen = false;
                    fn_paren_depth = 0;
                    fn_name_state = 1;
                }
            } else if (brackets_.size() == 1 && brackets_[0] == '{') {
                bool allow = (skip_ == BodySkip::all && block_kind != 0) || (block_kind == 1);
                if (allow && t.kind == Tok::kw_fn) {
                    in_fn = true;
                    fn_generic = false;
                    fn_seen_lparen = false;
                    fn_paren_depth = 0;
                    fn_name_state = 1;
                }
            }
        };
        while (true) {
            space |= skip_space_and_comments();
            if (pos_ >= end_) break;
            char c = src_[pos_];
            if (c == '\n') {
                pos_++;
                // A newline ends a statement only at top level or directly inside braces.
                bool in_braces = brackets_.empty() || brackets_.back() == '{';
                if (in_braces && !out_.empty() && out_.back().kind != Tok::newline) {
                    push(Tok::newline, pos_ - 1, pos_);
                    if (skip_ != BodySkip::none) track_token(out_.back());
                }
                space = true;
                continue;
            }
            std::size_t before = out_.size();
            lex_token();
            if (out_.size() > before) {
                out_.back().space_before = space;
                if (skip_ != BodySkip::none) track_token(out_.back());
            }
            space = false;
        }
        if (!brackets_.empty()) {
            diags_.error(Span{file_, open_at_.back(), open_at_.back() + 1},
                         std::string("unclosed `") + brackets_.back() + "`");
        }
        check_text(from);
        Token eof;
        eof.kind = Tok::eof;
        eof.span = Span{file_, end_, end_};
        out_.push_back(eof);
        return std::move(out_);
    }

private:
    Span span(std::uint32_t a, std::uint32_t b) const { return Span{file_, a, b}; }

    Token& push(Tok kind, std::uint32_t a, std::uint32_t b) {
        Token t;
        t.kind = kind;
        t.span = span(a, b);
        out_.push_back(t);
        return out_.back();
    }

    static std::string shown_byte(char c) {
        char hex[8];
        std::snprintf(hex, sizeof hex, "0x%02X", static_cast<unsigned char>(c));
        return hex;
    }

    // Everything that reads text counts on it being UTF-8, so a literal that isn't can't be let through.
    // A comment may hold anything.
    void check_text(std::uint32_t from) {
        if (from >= end_ || utf8_error(src_.substr(from, end_ - from)) == std::string_view::npos) return;
        for (const Token& t : out_) {
            if (t.kind != Tok::string_lit && t.kind != Tok::char_lit) continue;
            for (std::uint32_t at = t.span.begin; at < t.span.end;) {
                std::size_t bad = utf8_error(src_.substr(at, t.span.end - at));
                if (bad == std::string_view::npos) break;
                at += static_cast<std::uint32_t>(bad);
                // An expression in `{...}` is read on its own, later.
                const StringPart* in = nullptr;
                for (const StringPart& p : t.parts) {
                    if (p.is_expr && p.span.begin <= at && at < p.span.end) in = &p;
                }
                if (in) {
                    at = in->span.end;
                    continue;
                }
                diags_.error(span(at, at + 1), "the byte " + shown_byte(src_[at]) + " here isn't UTF-8, which a source file is; save the file "
                                               "as UTF-8, or keep bytes in an array, such as `[0xFFu8]`");
                break;
            }
        }
    }

    char peek(std::uint32_t ahead = 0) const { return pos_ + ahead < end_ ? src_[pos_ + ahead] : '\0'; }

    // Skips spaces, tabs, carriage returns and `//` comments, but not newlines. A `///` comment
    // becomes a doc comment token. Returns whether anything was skipped.
    bool skip_space_and_comments() {
        bool skipped = false;
        while (pos_ < end_) {
            char c = src_[pos_];
            if (c == ' ' || c == '\t' || c == '\r') {
                pos_++;
                skipped = true;
            } else if (c == '/' && peek(1) == '/') {
                std::uint32_t start = pos_;
                bool doc = peek(2) == '/' && peek(3) != '/';
                while (pos_ < end_ && src_[pos_] != '\n') pos_++;
                if (doc) {
                    Token& t = push(Tok::doc_comment, start, pos_);
                    std::uint32_t text = start + 3;
                    if (text < pos_ && src_[text] == ' ') text++;
                    t.digits = std::string_view(src_).substr(text, pos_ - text);
                    if (!t.digits.empty() && t.digits.back() == '\r') t.digits.remove_suffix(1);
                }
                skipped = true;
            } else {
                break;
            }
        }
        return skipped;
    }

    void lex_token() {
        std::uint32_t start = pos_;
        char c = src_[pos_];
        if (is_ident_start(c)) {
            while (pos_ < end_ && is_ident_char(src_[pos_])) pos_++;
            std::string_view text = std::string_view(src_).substr(start, pos_ - start);
            // `name"..."` with nothing between them is a prefixed string.
            if (pos_ < end_ && src_[pos_] == '"') {
                lex_string(start, names_.intern(text));
                return;
            }
            if (text == "b" && pos_ < end_ && src_[pos_] == '\'') {
                lex_byte(start);
                return;
            }
            Tok kw = lookup_keyword(text);
            if (kw != Tok::ident) {
                push(kw, start, pos_);
                return;
            }
            push(Tok::ident, start, pos_).name = names_.intern(text);
            return;
        }
        if (is_digit(c)) {
            lex_number();
            return;
        }
        if (c == '"') {
            lex_string(start, Name{});
            return;
        }
        if (c == '#') {
            std::uint32_t p = pos_;
            while (p < end_ && src_[p] == '#') p++;
            if (p < end_ && src_[p] == '"') {
                lex_raw_string(start);
                return;
            }
        }
        if (c == '\'') {
            lex_char();
            return;
        }
        lex_punct();
    }

    void lex_punct() {
        std::uint32_t start = pos_;
        char c = src_[pos_];
        char n1 = peek(1), n2 = peek(2), n3 = peek(3);
        auto emit = [&](Tok kind, std::uint32_t len) {
            pos_ += len;
            push(kind, start, pos_);
        };
        switch (c) {
            case '(': case '[': case '{':
                brackets_.push_back(c);
                open_at_.push_back(start);
                emit(c == '(' ? Tok::lparen : c == '[' ? Tok::lbracket : Tok::lbrace, 1);
                return;
            case ')': case ']': case '}': {
                char open = c == ')' ? '(' : c == ']' ? '[' : '{';
                if (brackets_.empty()) {
                    diags_.error(span(start, start + 1), std::string("`") + c + "` without a matching `" + open + "`");
                } else {
                    if (brackets_.back() != open) {
                        diags_.error(span(start, start + 1),
                                     std::string("`") + c + "` closes `" + brackets_.back() + "`");
                    }
                    brackets_.pop_back();
                    open_at_.pop_back();
                }
                // A newline right before a closing brace ends the last statement in it, and is no
                // longer needed.
                emit(c == ')' ? Tok::rparen : c == ']' ? Tok::rbracket : Tok::rbrace, 1);
                return;
            }
            case ',': emit(Tok::comma, 1); return;
            case ';': emit(Tok::semicolon, 1); return;
            case '@': emit(Tok::at, 1); return;
            case '~': emit(Tok::tilde, 1); return;
            case ':': emit(Tok::colon, 1); return;
            case '.':
                if (n1 == '.' && n2 == '=') emit(Tok::dotdoteq, 3);
                else if (n1 == '.') emit(Tok::dotdot, 2);
                else emit(Tok::dot, 1);
                return;
            case '-':
                if (n1 == '>') emit(Tok::arrow, 2);
                else if (n1 == '=') emit(Tok::minus_eq, 2);
                else emit(Tok::minus, 1);
                return;
            case '=':
                if (n1 == '>') emit(Tok::fat_arrow, 2);
                else if (n1 == '=') emit(Tok::eqeq, 2);
                else emit(Tok::eq, 1);
                return;
            case '?':
                if (n1 == '?') emit(Tok::question_question, 2);
                else if (n1 == '.') emit(Tok::question_dot, 2);
                else emit(Tok::question, 1);
                return;
            case '!':
                if (n1 == '=') emit(Tok::ne, 2);
                else emit(Tok::bang, 1);
                return;
            case '|': if (n1 == '=') emit(Tok::pipe_eq, 2); else emit(Tok::pipe, 1); return;
            case '+': if (n1 == '=') emit(Tok::plus_eq, 2); else emit(Tok::plus, 1); return;
            case '*': if (n1 == '=') emit(Tok::star_eq, 2); else emit(Tok::star, 1); return;
            case '/': if (n1 == '=') emit(Tok::slash_eq, 2); else emit(Tok::slash, 1); return;
            case '%': if (n1 == '=') emit(Tok::percent_eq, 2); else emit(Tok::percent, 1); return;
            case '&': if (n1 == '=') emit(Tok::amp_eq, 2); else emit(Tok::amp, 1); return;
            case '^': if (n1 == '=') emit(Tok::caret_eq, 2); else emit(Tok::caret, 1); return;
            case '<':
                if (n1 == '<' && n2 == '=') emit(Tok::shl_eq, 3);
                else if (n1 == '<') emit(Tok::shl, 2);
                else if (n1 == '=') emit(Tok::le, 2);
                else emit(Tok::lt, 1);
                return;
            case '>':
                // `>>` and `>>>` are lexed as one token each; the parser splits them where they
                // close generic arguments, as in `List<List<i32>>`.
                if (n1 == '>' && n2 == '>' && n3 == '=') emit(Tok::ushr_eq, 4);
                else if (n1 == '>' && n2 == '>') emit(Tok::ushr, 3);
                else if (n1 == '>' && n2 == '=') emit(Tok::shr_eq, 3);
                else if (n1 == '>') emit(Tok::shr, 2);
                else if (n1 == '=') emit(Tok::ge, 2);
                else emit(Tok::gt, 1);
                return;
            default:
                break;
        }
        // Skip one whole UTF-8 character, so the message names it.
        std::uint32_t len = 1;
        auto b = static_cast<unsigned char>(c);
        if (b >= 0xF0) len = 4;
        else if (b >= 0xE0) len = 3;
        else if (b >= 0xC0) len = 2;
        pos_ = std::min(pos_ + len, end_);
        if (len > 1 || b >= 0x80) {
            if (utf8_error(src_.substr(start, pos_ - start)) != std::string_view::npos) {
                pos_ = start + 1;
                diags_.error(span(start, pos_), "unexpected byte " + shown_byte(c) + ", which isn't UTF-8, as a source file is");
                return;
            }
        }
        std::string what = "unexpected character `" + std::string(src_.substr(start, pos_ - start)) + "`";
        // Outside ASCII, its code point too, since some are blank, and others look like ASCII.
        if (len > 1 && pos_ - start == len) {
            std::uint32_t cp = b & (0x7F >> len);
            for (std::uint32_t i = 1; i < len; i++) cp = cp << 6 | (static_cast<unsigned char>(src_[start + i]) & 0x3F);
            char hex[16];
            std::snprintf(hex, sizeof hex, "U+%04X", static_cast<unsigned>(cp));
            what += std::string(" (") + hex + ")";
            if (cp == 0xFEFF) what += ", a byte order mark, which only the start of a file may have";
        }
        diags_.error(span(start, pos_), what);
    }

    void lex_number() {
        std::uint32_t start = pos_;
        int radix = 10;
        if (src_[pos_] == '0' && (peek(1) == 'x' || peek(1) == 'X' || peek(1) == 'b' || peek(1) == 'B' ||
                                  peek(1) == 'o' || peek(1) == 'O')) {
            char r = peek(1);
            radix = (r == 'x' || r == 'X') ? 16 : (r == 'b' || r == 'B') ? 2 : 8;
            pos_ += 2;
        }
        std::uint32_t digits_start = pos_;
        bool clean = true;  // no underscores or uppercase 'E', so `src_` holds the exact digits
        char buf[64];
        std::size_t buf_len = 0;
        std::string overflow_digits;
        auto push_ch = [&](char ch) {
            if (overflow_digits.empty()) {
                if (buf_len < sizeof buf) {
                    buf[buf_len++] = ch;
                } else {
                    overflow_digits.assign(buf, buf_len);
                    overflow_digits += ch;
                }
            } else {
                overflow_digits += ch;
            }
        };
        auto copy_prefix_if_clean = [&]() {
            if (!clean) return;
            clean = false;
            std::uint32_t n = pos_ - digits_start;
            if (n <= sizeof buf) {
                std::memcpy(buf, src_.data() + digits_start, n);
                buf_len = n;
            } else {
                overflow_digits.assign(src_.data() + digits_start, n);
            }
        };
        auto take_digits = [&](int base) {
            while (pos_ < end_) {
                char c = src_[pos_];
                if (c == '_') {
                    copy_prefix_if_clean();
                    pos_++;
                } else if (digit_value(c) < base) {
                    if (!clean) push_ch(c);
                    pos_++;
                } else {
                    break;
                }
            }
        };
        take_digits(radix);
        bool is_float = false;
        // A fraction needs a digit after the dot, so `0..3` is a range, and right after a `.` a
        // number is always an integer, so `t.0.1` is two field accesses.
        bool after_dot = !out_.empty() && out_.back().kind == Tok::dot && !out_.back().space_before;
        if (radix == 10 && !after_dot && peek() == '.' && is_digit(peek(1))) {
            is_float = true;
            if (!clean) push_ch('.');
            pos_++;
            take_digits(10);
        }
        if (radix == 10 && !after_dot && (peek() == 'e' || peek() == 'E') &&
            (is_digit(peek(1)) || ((peek(1) == '+' || peek(1) == '-') && is_digit(peek(2))))) {
            is_float = true;
            if (peek() == 'E') copy_prefix_if_clean();
            if (!clean) push_ch('e');
            pos_++;
            if (peek() == '+' || peek() == '-') {
                char sign = src_[pos_++];
                if (!clean) push_ch(sign);
            }
            take_digits(10);
        }
        std::uint32_t digits_end = pos_;
        std::uint32_t suffix_start = pos_;
        while (pos_ < end_ && is_ident_char(src_[pos_])) pos_++;
        std::string_view suffix = std::string_view(src_).substr(suffix_start, pos_ - suffix_start);
        if (suffix == "f32" || suffix == "f64") is_float = radix == 10 ? true : is_float;

        Token& t = push(is_float ? Tok::float_lit : Tok::int_lit, start, pos_);
        std::string_view dview = clean ? std::string_view(src_).substr(digits_start, digits_end - digits_start)
                                       : overflow_digits.empty() ? arena_.copy(std::string_view(buf, buf_len))
                                                                 : arena_.copy(overflow_digits);
        t.digits = dview;
        t.suffix = suffix;
        if (dview.empty()) {
            diags_.error(t.span, "a number needs at least one digit");
            return;
        }
        if (!is_float) {
            std::uint64_t v = 0;
            for (char c : dview) {
                auto d = static_cast<std::uint64_t>(digit_value(c));
                if (v > (UINT64_MAX - d) / static_cast<std::uint64_t>(radix)) t.overflow = true;
                v = v * static_cast<std::uint64_t>(radix) + d;
            }
            t.int_value = v;
        }
    }

    // Decodes one escape after a backslash at pos_. Returns the code point, or -1 on error.
    std::int64_t escape() {
        std::uint32_t start = pos_ - 1;
        char c = peek();
        pos_++;
        switch (c) {
            case 'n': return '\n';
            case 't': return '\t';
            case 'r': return '\r';
            case '0': return 0;
            case '\\': return '\\';
            case '"': return '"';
            case '\'': return '\'';
            case '{': return '{';
            case '}': return '}';
            case 'u': {
                if (peek() != '{') break;
                pos_++;
                std::uint32_t cp = 0;
                int n = 0;
                while (pos_ < end_ && digit_value(src_[pos_]) < 16 && n < 7) {
                    cp = cp * 16 + static_cast<std::uint32_t>(digit_value(src_[pos_++]));
                    n++;
                }
                if (peek() != '}' || n == 0 || cp > 0x10FFFF || (cp >= 0xD800 && cp <= 0xDFFF)) {
                    diags_.error(span(start, pos_), "`\\u{...}` needs 1 to 6 hex digits naming a Unicode scalar value");
                    if (peek() == '}') pos_++;
                    return -1;
                }
                pos_++;
                return cp;
            }
            default: break;
        }
        diags_.error(span(start, pos_), "unknown escape `\\" + std::string(1, c) + "`");
        return -1;
    }

    // One UTF-8 code point at pos_, advancing past it.
    std::uint32_t utf8_char() {
        auto b0 = static_cast<unsigned char>(src_[pos_]);
        int len = b0 < 0x80 ? 1 : b0 >= 0xF0 ? 4 : b0 >= 0xE0 ? 3 : b0 >= 0xC0 ? 2 : 1;
        std::uint32_t cp = len == 1 ? b0 : len == 2 ? (b0 & 0x1F) : len == 3 ? (b0 & 0x0F) : (b0 & 0x07);
        pos_++;
        for (int i = 1; i < len && pos_ < end_; i++) cp = (cp << 6) | (static_cast<unsigned char>(src_[pos_++]) & 0x3F);
        return cp;
    }

    void lex_char() {
        std::uint32_t start = pos_;
        pos_++;  // the quote
        std::int64_t cp = -1;
        if (peek() == '\\') {
            pos_++;
            cp = escape();
        } else if (peek() != '\'' && peek() != '\n' && pos_ < end_) {
            cp = utf8_char();
        }
        if (peek() != '\'') {
            while (pos_ < end_ && src_[pos_] != '\'' && src_[pos_] != '\n') pos_++;
            if (peek() == '\'') pos_++;
            diags_.error(span(start, pos_), "a character literal holds exactly one character");
            push(Tok::char_lit, start, pos_);
            return;
        }
        pos_++;
        Token& t = push(Tok::char_lit, start, pos_);
        t.int_value = cp < 0 ? 0 : static_cast<std::uint64_t>(cp);
    }

    // `b'0'`, a byte literal: a u8, lexed as the integer literal it stands for, so `b'0'` is
    // `48u8` everywhere, patterns included. It holds an ASCII character, one of the character
    // escapes below 128, or `\xHH` for any byte.
    void lex_byte(std::uint32_t start) {
        pos_++;  // the quote
        std::int64_t v = -1;
        bool hex = false, empty = false;
        if (peek() == '\\' && peek(1) == 'x') {
            pos_ += 2;
            int n = 0;
            std::int64_t b = 0;
            while (n < 2 && pos_ < end_ && digit_value(src_[pos_]) < 16) {
                b = b * 16 + digit_value(src_[pos_++]);
                n++;
            }
            hex = true;
            if (n == 2) v = b;
            else diags_.error(span(start, pos_), "`\\x` in a byte literal needs two hex digits, such as `b'\\x7F'`");
        } else if (peek() == '\\') {
            pos_++;
            v = escape();
        } else if (peek() != '\'' && peek() != '\n' && pos_ < end_) {
            v = utf8_char();
        } else {
            empty = true;  // `b''`
        }
        if (peek() != '\'' || empty) {
            while (pos_ < end_ && src_[pos_] != '\'' && src_[pos_] != '\n') pos_++;
            if (peek() == '\'') pos_++;
            diags_.error(span(start, pos_), "a byte literal holds exactly one byte");
            v = 0;
        } else {
            pos_++;
            if (!hex && v >= 0x80) {
                diags_.error(span(start, pos_), "a byte literal holds an ASCII character; write `\\xHH` for a byte above 127");
                v = 0;
            }
        }
        Token& t = push(Tok::int_lit, start, pos_);
        t.int_value = v < 0 ? 0 : static_cast<std::uint64_t>(v);
        t.digits = arena_.copy(std::to_string(t.int_value));
        t.suffix = "u8";
    }

    // A string literal from the opening quote at pos_, with `{expr}` interpolations. The
    // expressions are kept as spans and parsed later.
    void lex_string(std::uint32_t start, Name prefix) {
        pos_++;  // the quote
        // Fast path: plain string with no escapes, braces, or newlines (most literals).
        std::uint32_t scan = pos_;
        while (scan < end_) {
            char c = src_[scan];
            if (c == '"' || c == '\\' || c == '{' || c == '}' || c == '\n') break;
            scan++;
        }
        if (scan < end_ && src_[scan] == '"') {
            std::string_view plain = std::string_view(src_).substr(pos_, scan - pos_);
            pos_ = scan + 1;
            Token& t = push(Tok::string_lit, start, pos_);
            t.name = prefix;
            if (!plain.empty()) {
                StringPart p;
                p.text = plain;
                t.parts = arena_.make_slice(p);
            }
            return;
        }
        std::vector<StringPart> parts;
        std::string text;
        if (scan > pos_) {
            text.assign(src_.data() + pos_, scan - pos_);
            pos_ = scan;
        }
        auto flush_text = [&] {
            if (!text.empty()) {
                StringPart p;
                p.text = arena_.copy(text);
                parts.push_back(p);
                text.clear();
            }
        };
        bool closed = false;
        while (pos_ < end_) {
            char c = src_[pos_];
            if (c == '"') {
                pos_++;
                closed = true;
                break;
            }
            if (c == '\n') break;
            if (c == '\\') {
                pos_++;
                std::int64_t cp = escape();
                if (cp >= 0) append_utf8(text, static_cast<std::uint32_t>(cp));
                continue;
            }
            if (c == '{') {
                flush_text();
                std::uint32_t expr_start = ++pos_;
                if (!skip_interpolation()) {
                    diags_.error(span(expr_start - 1, pos_), "unclosed `{` in a string; write `\\{` for a brace");
                    break;
                }
                StringPart p;
                p.is_expr = true;
                p.span = span(expr_start, pos_ - 1);
                if (quoted_at_both_ends(expr_start, pos_ - 1)) {
                    diags_.error(span(expr_start - 1, pos_), "an interpolation can't start and end with a string, which is how "
                                                             "`\"{\"` and `\"}\"` on one line read; write `\\{` for a brace, "
                                                             "or put the expression in parentheses");
                    // Parsed as nothing, as an empty one is, so the code it swallowed gets no
                    // errors of its own.
                    p.span = span(expr_start, expr_start);
                    parts.push_back(p);
                    continue;
                }
                split_spec(p);
                if (p.span.begin == p.span.end) diags_.error(span(expr_start - 1, pos_), "empty `{}` in a string");
                parts.push_back(p);
                continue;
            }
            if (c == '}') {
                diags_.error(span(pos_, pos_ + 1), "`}` in a string; write `\\}` for a brace");
                pos_++;
                continue;
            }
            text += c;
            pos_++;
        }
        flush_text();
        if (!closed) diags_.error(span(start, pos_), "unclosed string literal");
        Token& t = push(Tok::string_lit, start, pos_);
        t.name = prefix;
        t.parts = arena_.copy(parts);
    }

    // `#"..."#`, a raw string (D125), for text full of braces, quotes and backslashes, such as
    // code an attribute generates. Nothing in it is an escape, `{` and `}` are themselves, and
    // `#{expr}` interpolates, even straight after a quote. With more `#`s at both ends, such as
    // `##"..."##`, the text can hold `"#`, and interpolation takes as many: `##{expr}`. One whose
    // `#"` ends its line is a block:
    // its text is the lines up to the closing line, less the closing line's indentation, so it can
    // be indented with the code around it.
    void lex_raw_string(std::uint32_t start) {
        std::uint32_t hashes = 0;
        while (src_[pos_] == '#') {
            hashes++;
            pos_++;
        }
        pos_++;  // the quote
        auto closes_at = [&](std::uint32_t p) {
            if (src_[p] != '"') return false;
            for (std::uint32_t i = 1; i <= hashes; i++) {
                if (p + i >= end_ || src_[p + i] != '#') return false;
            }
            // `"#{name}` is a quote and an interpolation, as generated code often wants, since
            // nothing follows a string with `{`.
            return !(p + hashes + 1 < end_ && src_[p + hashes + 1] == '{');
        };
        auto interpolates_at = [&](std::uint32_t p) {
            for (std::uint32_t i = 0; i < hashes; i++) {
                if (p + i >= end_ || src_[p + i] != '#') return false;
            }
            return p + hashes < end_ && src_[p + hashes] == '{';
        };
        std::uint32_t after = pos_;
        if (after < end_ && src_[after] == '\r') after++;
        bool block = after < end_ && src_[after] == '\n';
        std::uint32_t first = block ? after + 1 : pos_;
        // An inline raw string that crosses a newline is always an error. Only
        // recover through a likely closing mark, never another string or comment.
        auto recover = [&](std::uint32_t newline) -> std::uint32_t {
            auto line = start;
            while (line > 0 && src_[line - 1] != '\n') line--;
            auto code = line;
            while (code < start && (src_[code] == ' ' || src_[code] == '\t')) code++;
            auto indent = src_.substr(line, code - line);
            for (auto p = newline + 1; p < end_;) {
                auto begin = p;
                auto rest = src_.substr(p, end_ - p);
                auto text = rest.substr(0, rest.find('\n'));
                auto first_byte = text.find_first_not_of(" \t\r");
                auto limit = p + static_cast<std::uint32_t>(text.size());
                if (first_byte != std::string_view::npos) {
                    // A leading comma can introduce the next argument, even on another line.
                    if (!text.starts_with(indent) || text[first_byte] == ',') return 0;
                    while (p < limit) {
                        if (closes_at(p)) {
                            auto next = p + hashes + 1;
                            auto tail = src_.substr(next, limit - next);
                            if (!tail.empty() && (tail.front() == '#' || is_ident_char(tail.front()))) return 0;
                            // Another quote could end an ordinary string, as in println("# text").
                            // After closing brackets, allow a quoted comment or a second
                            // argument of the surrounding call.
                            if (tail.find('"') != std::string_view::npos) {
                                auto prefix = text.substr(0, p - begin);
                                if (prefix.find_first_not_of(" \t)]}") != std::string_view::npos) return 0;
                                auto suffix = tail.substr(tail.find_first_not_of(" \t"));
                                if (!suffix.starts_with("//") &&
                                    (brackets_.empty() || brackets_.back() != '(' || !tail.starts_with(')'))) return 0;
                            }
                            return next;
                        }
                        auto here = src_.substr(p, limit - p);
                        if (here.starts_with('=') || here.starts_with("//") || here.starts_with("#\"")) return 0;
                        if (interpolates_at(p)) {
                            pos_ = p + hashes + 1;
                            if (!skip_interpolation() || pos_ > limit) return 0;
                            p = pos_;
                        } else {
                            p++;
                        }
                    }
                    // Don't skip an entire statement at the original indentation.
                    if (first_byte == indent.size()) return 0;
                }
                if (limit == end_) break;
                p = limit + 1;
            }
            return 0;
        };
        std::uint32_t recovery = 0;
        // Find the end first: a block's closing line says how much indentation its lines lose.
        std::uint32_t close = 0;
        bool found = false;
        for (std::uint32_t p = first; p < end_;) {
            // Only a quote, a `#` or a line break can matter, so the rest is passed over at once.
            p = find_any3(src_, p, end_, '"', '#', '\n');
            if (p >= end_) break;
            if (closes_at(p)) {
                close = p;
                found = true;
                break;
            }
            if (!block && src_[p] == '\n') {
                recovery = recover(p);
                break;
            }
            if (interpolates_at(p)) {
                pos_ = p + hashes + 1;
                if (!skip_interpolation()) break;
                p = pos_;
                continue;
            }
            p++;
        }
        if (!found) {
            pos_ = start + hashes + 1;
            while (pos_ < end_ && src_[pos_] != '\n') pos_++;
            auto end = pos_;
            if (end < end_ && src_[end - 1] == '\r') end--;
            diags_.error(span(start, end), block ? "unclosed raw string: it ends at `\"" + std::string(hashes, '#') + "`"
                                                 : "unclosed raw string; one that spans lines starts its text on the line after `#\"`");
            if (recovery) pos_ = recovery;
            push(Tok::string_lit, start, pos_);
            return;
        }
        std::uint32_t end = close;  // the text ends here
        std::string_view indent;
        if (block) {
            std::uint32_t line = close;
            while (line > first && src_[line - 1] != '\n') line--;
            indent = std::string_view(src_).substr(line, close - line);
            for (char ch : indent) {
                if (ch != ' ' && ch != '\t') {
                    diags_.error(span(close, close + 1 + hashes), "a block's closing `\"" + std::string(hashes, '#') +
                                                                      "` goes on a line of its own");
                    indent = {};
                    break;
                }
            }
            // The line break before the closing line isn't part of the text.
            end = line > first ? line - 1 : first;
            if (end > first && src_[end - 1] == '\r') end--;
            if (line == first) end = first;
        }
        std::vector<StringPart> parts;
        std::string text;
        auto flush_text = [&] {
            if (!text.empty()) {
                StringPart part;
                part.text = arena_.copy(text);
                parts.push_back(part);
                text.clear();
            }
        };
        bool line_start = block;
        for (std::uint32_t p = first; p < end;) {
            if (line_start) {
                line_start = false;
                std::uint32_t q = p;
                while (q < end && (src_[q] == ' ' || src_[q] == '\t')) q++;
                bool blank = q >= end || src_[q] == '\n' || src_[q] == '\r';
                if (std::string_view(src_).substr(p, indent.size()) == indent) {
                    p += static_cast<std::uint32_t>(indent.size());
                } else if (blank) {
                    p = q;
                } else {
                    diags_.error(span(p, q), "this line is indented less than the raw string's closing `\"" +
                                                 std::string(hashes, '#') + "`, whose indentation every line loses");
                    p = q;
                }
                continue;
            }
            char ch = src_[p];
            if (ch == '\r' && p + 1 < end && src_[p + 1] == '\n') {
                p++;
                continue;
            }
            if (ch == '\n') {
                text += '\n';
                p++;
                line_start = true;
                continue;
            }
            if (interpolates_at(p)) {
                flush_text();
                std::uint32_t expr_start = p + hashes + 1;
                pos_ = expr_start;
                skip_interpolation();
                StringPart part;
                part.is_expr = true;
                part.span = span(expr_start, pos_ - 1);
                split_spec(part);
                if (part.span.begin == part.span.end) {
                    diags_.error(span(p, pos_), "empty `" + std::string(hashes, '#') + "{}` in a raw string");
                }
                parts.push_back(part);
                p = pos_;
                continue;
            }
            // The text up to the next line break or `#`, at once.
            std::uint32_t q = find_any3(src_, p + 1, end, '\n', '\r', '#');
            text.append(src_.data() + p, q - p);
            p = q;
        }
        flush_text();
        pos_ = close + 1 + hashes;
        Token& t = push(Tok::string_lit, start, pos_);
        t.parts = arena_.copy(parts);
    }

    // Whether the interpolation in `src_[b, e)` starts with a `"` and ends with one, format and all
    // (CLX-460). That's what `"{"` and `"}"` on one line make of the code between them: in
    // `s.contains("{") or s.contains("}")`, the `{` opens an interpolation of the string
    // `") or s.contains("`, and the one literal runs to the last quote. Code such as `{"a" < "b"}`
    // has the same shape, so it goes in parentheses. `{"":>8}` and `{"-".repeat(n)}` don't.
    bool quoted_at_both_ends(std::uint32_t b, std::uint32_t e) const {
        while (b < e && (src_[b] == ' ' || src_[b] == '\t')) b++;
        while (e > b && (src_[e - 1] == ' ' || src_[e - 1] == '\t')) e--;
        return e - b >= 2 && src_[b] == '"' && src_[e - 1] == '"';
    }

    // `{x:spec}`: the expression ends at the first `:` outside brackets, strings and runes, and
    // the format after it says how its value is written. Nothing else in an expression has a `:`
    // outside brackets, except a closure's parameter types, which go in parentheses there.
    void split_spec(StringPart& part) {
        std::uint32_t b = part.span.begin, e = part.span.end;
        std::uint32_t colon = spec_colon(b, e);
        if (colon == e) return;
        part.span = span(b, colon);
        part.spec = parse_spec(colon + 1, e);
    }

    std::uint32_t spec_colon(std::uint32_t b, std::uint32_t e) const {
        int depth = 0;
        for (std::uint32_t p = b; p < e; p++) {
            char c = src_[p];
            if (c == '(' || c == '[' || c == '{') {
                depth++;
            } else if (c == ')' || c == ']' || c == '}') {
                depth--;
            } else if (c == '"') {
                p = past_quoted(p + 1, e) - 1;
            } else if (c == '\'') {
                std::uint32_t q = p + 1;
                if (q < e && src_[q] == '\\') q += 2;
                while (q < e && src_[q] != '\'') q++;
                p = q;  // the closing quote, which the loop steps past
            } else if (c == '#') {
                std::uint32_t q = p, hashes = 0;
                while (q < e && src_[q] == '#') {
                    q++;
                    hashes++;
                }
                if (q < e && src_[q] == '"') p = past_raw(q + 1, e, hashes) - 1;
            } else if (c == ':' && depth == 0) {
                return p;
            }
        }
        return e;
    }

    // Past the closing quote of a string whose text starts at `p`, through its `{...}` parts.
    std::uint32_t past_quoted(std::uint32_t p, std::uint32_t e) const {
        while (p < e) {
            char c = src_[p];
            if (c == '\\') {
                p += 2;
                continue;
            }
            if (c == '"') return p + 1;
            if (c == '{') {
                p = past_braces(p + 1, e);
                continue;
            }
            p++;
        }
        return e;
    }

    // Past the `}` that closes a `{` just before `p`.
    std::uint32_t past_braces(std::uint32_t p, std::uint32_t e) const {
        int depth = 0;
        while (p < e) {
            char c = src_[p];
            if (c == '"') {
                p = past_quoted(p + 1, e);
                continue;
            }
            if (c == '{') {
                depth++;
            } else if (c == '}') {
                if (depth == 0) return p + 1;
                depth--;
            }
            p++;
        }
        return e;
    }

    // Past the closing quote and `#`s of a raw string whose text starts at `p`.
    std::uint32_t past_raw(std::uint32_t p, std::uint32_t e, std::uint32_t hashes) const {
        for (; p < e; p++) {
            if (src_[p] != '"') continue;
            std::uint32_t h = 0;
            while (h < hashes && p + 1 + h < e && src_[p + 1 + h] == '#') h++;
            if (h == hashes && !(p + 1 + h < e && src_[p + 1 + h] == '{')) return p + 1 + h;
        }
        return e;
    }

    // The format in `src_[b, e)`: `[[fill]align][+][#][0][width][,|_][.precision][kind]`, as
    // Rust's and Python's formats are written. Which parts a value's type takes is the checker's.
    FormatSpec parse_spec(std::uint32_t b, std::uint32_t e) {
        FormatSpec f;
        f.present = true;
        f.span = span(b, e);
        const std::string shape = "a format is `[[fill]align][+][#][0][width][,|_][.precision][x|X|o|b|e|E|%]`, such as `{x:>8}`, "
                                  "`{x:08.3}` or `{n:#x}`";
        if (b == e) {
            diags_.error(span(b - 1, e), "a `:` in `{...}` needs a format after it; " + shape);
            return f;
        }
        auto is_align = [](char c) { return c == '<' || c == '>' || c == '^'; };
        std::uint32_t p = b;
        // A fill is any rune before an alignment.
        unsigned char lead = static_cast<unsigned char>(src_[p]);
        std::uint32_t n = lead < 0x80 ? 1 : lead < 0xE0 ? 2 : lead < 0xF0 ? 3 : 4;
        if (p + n > e) n = 1;
        if (p + n < e && is_align(src_[p + n])) {
            std::uint32_t cp = n == 1 ? lead : lead & (0x7Fu >> n);
            for (std::uint32_t i = 1; i < n; i++) cp = cp << 6 | (static_cast<unsigned char>(src_[p + i]) & 0x3Fu);
            f.fill = cp;
            f.align = src_[p + n];
            p += n + 1;
        } else if (is_align(src_[p])) {
            f.align = src_[p++];
        }
        if (p < e && src_[p] == '+') {
            f.plus = true;
            p++;
        } else if (p < e && src_[p] == '-') {
            diags_.error(span(p, p + 1), "a negative number has its `-` already; `+` puts a sign on the others too");
            p++;
        }
        if (p < e && src_[p] == '#') {
            f.alt = true;
            p++;
        }
        std::uint32_t zero_at = p;
        if (p < e && src_[p] == '0') {
            f.zero = true;
            p++;
        }
        auto number = [&](std::uint32_t& out) {
            std::uint32_t start = p;
            std::uint64_t v = 0;
            while (p < e && src_[p] >= '0' && src_[p] <= '9') {
                v = v * 10 + static_cast<std::uint64_t>(src_[p] - '0');
                if (v > 65535) v = 65536;
                p++;
            }
            if (v > 65535) diags_.error(span(start, p), "a width or precision is at most 65535");
            out = static_cast<std::uint32_t>(v > 65535 ? 0 : v);
            return p > start;
        };
        bool has_width = number(f.width);
        if (f.zero && (!has_width || f.width == 0)) {
            diags_.error(span(zero_at, p), "`0` pads with zeros up to a width; give one too, such as `{x:05}`");
        }
        if (f.zero && f.align) {
            diags_.error(span(zero_at, zero_at + 1), "write a fill and an alignment or `0`, not both: `0` puts zeros after the sign");
        }
        if (p < e && (src_[p] == ',' || src_[p] == '_')) f.group = src_[p++];
        if (p < e && src_[p] == '.') {
            std::uint32_t dot = p++;
            std::uint32_t precision = 0;
            if (!number(precision)) {
                diags_.error(span(dot, p), "`.` needs a number after it, such as `{x:.2}` for two digits after the point");
            }
            f.precision = static_cast<std::int32_t>(precision);
        }
        if (p < e && std::string_view("xXobeE%").find(src_[p]) != std::string_view::npos) f.kind = src_[p++];
        if (p < e) {
            char c = src_[p];
            std::string msg;
            if (c == 'f' || c == 'F') {
                msg = "`f` isn't needed: `.2` already means two digits after the point, as in `{x:.2}`";
            } else if (c == 'd') {
                msg = "`d` isn't needed: integers are written in decimal unless the format says `x`, `X`, `o` or `b`";
            } else if (c == 's') {
                msg = "`s` isn't needed: text is written as it is";
            } else if (c == 'g' || c == 'G') {
                msg = "Calx has no `g`: `{x}` writes the shortest digits that read back, `{x:.2}` two digits after the point, "
                      "and `{x:e}` scientific notation";
            } else if (c == '?') {
                msg = "Calx has no debug format: `{x}` writes any value that can be shown";
            } else if (c == '=') {
                msg = "Calx has no `=` alignment: `0`, as in `{x:08}`, puts zeros after the sign";
            } else {
                msg = "unexpected `" + std::string(src_.substr(p, e - p)) + "` in the format; " + shape +
                      ". If the `:` belongs to the expression, put the expression in parentheses";
            }
            diags_.error(span(p, e), msg);
        }
        return f;
    }

    // Skips an interpolated expression up to and past its closing brace, through nested braces
    // and strings. Returns false if the line ends first.
    bool skip_interpolation() {
        int depth = 0;
        while (pos_ < end_) {
            char c = src_[pos_];
            if (c == '\n') return false;
            if (c == '#') {
                // A raw string, on this line: to its closing quote and `#`s, through its own
                // interpolations.
                std::uint32_t p = pos_, hashes = 0;
                while (p < end_ && src_[p] == '#') {
                    p++;
                    hashes++;
                }
                if (p < end_ && src_[p] == '"') {
                    pos_ = p + 1;
                    for (;;) {
                        if (pos_ >= end_ || src_[pos_] == '\n') return false;
                        std::uint32_t h = 0;
                        while (h < hashes && pos_ + 1 + h < end_ && src_[pos_ + 1 + h] == '#') h++;
                        bool after = pos_ + 1 + hashes < end_ && src_[pos_ + 1 + hashes] == '{';
                        if (src_[pos_] == '"' && h == hashes && !after) {
                            pos_ += 1 + hashes;
                            break;
                        }
                        std::uint32_t k = 0;
                        while (k < hashes && pos_ + k < end_ && src_[pos_ + k] == '#') k++;
                        if (k == hashes && pos_ + k < end_ && src_[pos_ + k] == '{') {
                            pos_ += k + 1;
                            if (!skip_interpolation()) return false;
                            continue;
                        }
                        pos_++;
                    }
                    continue;
                }
                pos_++;
                continue;
            }
            if (c == '"') {
                pos_++;
                while (pos_ < end_ && src_[pos_] != '"' && src_[pos_] != '\n') {
                    if (src_[pos_] == '\\') pos_++;
                    else if (src_[pos_] == '{') {
                        pos_++;
                        if (!skip_interpolation()) return false;
                        continue;
                    }
                    pos_++;
                }
                if (peek() != '"') return false;
                pos_++;
                continue;
            }
            if (c == '\'') {
                pos_++;
                if (peek() == '\\') pos_ += 2;
                while (pos_ < end_ && src_[pos_] != '\'' && src_[pos_] != '\n') pos_++;
                if (peek() == '\'') pos_++;
                continue;
            }
            if (c == '{') depth++;
            if (c == '}') {
                if (depth == 0) {
                    pos_++;
                    return true;
                }
                depth--;
            }
            pos_++;
        }
        return false;
    }

    // Skips from right after `{` up to and past its matching `}`, handling comments, strings,
    // raw strings (single- and multi-line), string interpolations, and char literals.
    // Returns false if EOF or an unclosed string is encountered (caller falls back to full lex).
    bool skip_brace_block() {
        int depth = 0;
        while (pos_ < end_) {
            char c = src_[pos_];
            if (c == '{') {
                depth++;
                pos_++;
                continue;
            }
            if (c == '}') {
                pos_++;
                if (depth == 0) return true;
                depth--;
                continue;
            }
            if (c == '/' && pos_ + 1 < end_ && src_[pos_ + 1] == '/') {
                pos_ += 2;
                while (pos_ < end_ && src_[pos_] != '\n') pos_++;
                continue;
            }
            if (c == '"') {
                pos_++;
                while (pos_ < end_) {
                    char sc = src_[pos_];
                    if (sc == '"') {
                        pos_++;
                        goto next_ch;
                    }
                    if (sc == '\n') return false;
                    if (sc == '\\') {
                        pos_ += (pos_ + 1 < end_) ? 2 : 1;
                        continue;
                    }
                    if (sc == '{') {
                        pos_++;
                        if (!skip_interpolation()) return false;
                        continue;
                    }
                    pos_++;
                }
                return false;
            }
            if (c == '\'') {
                pos_++;
                if (pos_ < end_ && src_[pos_] == '\\') pos_ += (pos_ + 1 < end_) ? 2 : 1;
                while (pos_ < end_ && src_[pos_] != '\'' && src_[pos_] != '\n') pos_++;
                if (pos_ >= end_ || src_[pos_] != '\'') return false;
                pos_++;
                continue;
            }
            if (c == '#') {
                std::uint32_t p = pos_, hashes = 0;
                while (p < end_ && src_[p] == '#') {
                    p++;
                    hashes++;
                }
                if (p < end_ && src_[p] == '"') {
                    pos_ = p + 1;
                    bool block = (pos_ < end_ && src_[pos_] == '\n') ||
                                 (pos_ + 1 < end_ && src_[pos_] == '\r' && src_[pos_ + 1] == '\n');
                    while (pos_ < end_) {
                        pos_ = find_any3(src_, pos_, end_, '"', '#', '\n');
                        if (pos_ >= end_) return false;
                        if (src_[pos_] == '"') {
                            std::uint32_t h = 0;
                            while (h < hashes && pos_ + 1 + h < end_ && src_[pos_ + 1 + h] == '#') h++;
                            bool after = pos_ + 1 + hashes < end_ && src_[pos_ + 1 + hashes] == '{';
                            if (h == hashes && !after) {
                                pos_ += 1 + hashes;
                                goto next_ch;
                            }
                            pos_++;
                            continue;
                        }
                        if (src_[pos_] == '\n') {
                            if (!block) return false;
                            pos_++;
                            continue;
                        }
                        // `#`
                        std::uint32_t k = 0;
                        while (k < hashes && pos_ + k < end_ && src_[pos_ + k] == '#') k++;
                        if (k == hashes && pos_ + k < end_ && src_[pos_ + k] == '{') {
                            pos_ += k + 1;
                            if (!skip_interpolation()) return false;
                            continue;
                        }
                        pos_++;
                    }
                    return false;
                }
                pos_ = p;
                continue;
            }
            pos_++;
        next_ch:;
        }
        return false;
    }

    std::string_view src_;
    std::uint32_t file_;
    std::uint32_t pos_;
    std::uint32_t end_;
    Names& names_;
    Arena& arena_;
    Diagnostics& diags_;
    BodySkip skip_ = BodySkip::none;
    std::vector<Token> out_;
    std::vector<char> brackets_;
    std::vector<std::uint32_t> open_at_;
};

}  // namespace

std::vector<Token> lex(const SourceFile& file, std::uint32_t file_id, std::uint32_t begin, std::uint32_t end,
                       Names& names, Arena& arena, Diagnostics& diags) {
    return Lexer(file, file_id, begin, end, names, arena, diags).run();
}

std::vector<Token> lex_skip_bodies(const SourceFile& file, std::uint32_t file_id, BodySkip skip,
                                   Names& names, Arena& arena, Diagnostics& diags) {
    return Lexer(file, file_id, 0, static_cast<std::uint32_t>(file.text.size()), names, arena, diags, skip).run();
}

}  // namespace calx
