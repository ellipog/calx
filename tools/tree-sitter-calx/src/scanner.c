// The tokens Calx's grammar can't say with regular expressions:
//
// - `_newline`, a line break where one ends a statement, an item, a field or a match arm. The
//   parser asks for it only where one can end something, so a line that ends in an operator or
//   `=` continues. One before a line that starts with `else` doesn't end anything, as in the
//   compiler, so `else` can start the line after an `if` block's `}`.
// - The text of strings, `"..."`, and of raw strings, `#"..."#`, whose number of `#`s says where
//   it ends and how an interpolation starts.
// - `string_prefix`, the `t` in `t"..."`.
// - `_generic_open`, a `<` right after a name, with no space before it, that starts generic
//   arguments, as in `choose<i64>(1, 2)`. With a space, `<` is less-than.

#include "tree_sitter/alloc.h"
#include "tree_sitter/parser.h"

#include <stdbool.h>
#include <stdint.h>
#include <string.h>

enum TokenType {
    NEWLINE,
    STRING_CONTENT,
    STRING_PREFIX,
    RAW_STRING_START,
    RAW_STRING_CONTENT,
    RAW_INTERPOLATION_START,
    RAW_STRING_END,
    GENERIC_OPEN,
    ERROR_SENTINEL,
};

// The raw strings open around the current position, innermost last: a raw string's
// interpolation can hold another.
#define MAX_DEPTH 64

typedef struct {
    uint8_t hashes;
    bool block;  // its `#"` ended its line, so its text can span lines
} RawString;

typedef struct {
    RawString stack[MAX_DEPTH];
    uint8_t depth;
} Scanner;

void *tree_sitter_calx_external_scanner_create(void) {
    Scanner *s = (Scanner *)ts_calloc(1, sizeof(Scanner));
    return s;
}

void tree_sitter_calx_external_scanner_destroy(void *payload) { ts_free(payload); }

unsigned tree_sitter_calx_external_scanner_serialize(void *payload, char *buffer) {
    Scanner *s = (Scanner *)payload;
    unsigned n = 0;
    buffer[n++] = (char)s->depth;
    for (uint8_t i = 0; i < s->depth && n + 2 <= TREE_SITTER_SERIALIZATION_BUFFER_SIZE; i++) {
        buffer[n++] = (char)s->stack[i].hashes;
        buffer[n++] = (char)s->stack[i].block;
    }
    return n;
}

void tree_sitter_calx_external_scanner_deserialize(void *payload, const char *buffer, unsigned length) {
    Scanner *s = (Scanner *)payload;
    s->depth = 0;
    if (length == 0) return;
    uint8_t depth = (uint8_t)buffer[0];
    unsigned n = 1;
    for (uint8_t i = 0; i < depth && n + 2 <= length; i++) {
        s->stack[i].hashes = (uint8_t)buffer[n++];
        s->stack[i].block = buffer[n++] != 0;
        s->depth = i + 1;
    }
}

static inline void advance(TSLexer *lexer) { lexer->advance(lexer, false); }
static inline void skip(TSLexer *lexer) { lexer->advance(lexer, true); }

static inline bool is_ident_start(int32_t c) {
    return (c >= 'a' && c <= 'z') || (c >= 'A' && c <= 'Z') || c == '_';
}

static inline bool is_ident_char(int32_t c) { return is_ident_start(c) || (c >= '0' && c <= '9'); }

static inline bool is_space(int32_t c) { return c == ' ' || c == '\t' || c == '\r' || c == '\f'; }

// --- line breaks ----------------------------------------------------------------------------

static bool match_word(TSLexer *lexer, const char *word) {
    for (const char *p = word; *p; p++) {
        if (lexer->lookahead != *p) return false;
        advance(lexer);
    }
    return !is_ident_char(lexer->lookahead);
}

// After a line break, which the caller has marked as the token's end: whether the next line
// that holds code starts with `else`, so the break doesn't end the `if`. Comment lines between
// them don't count, as the compiler doesn't see them.
static bool else_follows(TSLexer *lexer) {
    for (;;) {
        while (is_space(lexer->lookahead) || lexer->lookahead == '\n') advance(lexer);
        if (lexer->lookahead != '/') break;
        advance(lexer);
        if (lexer->lookahead != '/') return false;
        while (lexer->lookahead != '\n' && !lexer->eof(lexer)) advance(lexer);
    }
    return match_word(lexer, "else");
}

// --- strings --------------------------------------------------------------------------------

// The text of a `"..."` string up to its next escape, interpolation or end. A string ends at its
// line's end, as in the compiler.
static bool scan_string_content(TSLexer *lexer) {
    bool any = false;
    for (;;) {
        int32_t c = lexer->lookahead;
        if (c == '"' || c == '\\' || c == '{' || c == '}' || c == '\n' || lexer->eof(lexer)) break;
        advance(lexer);
        any = true;
    }
    if (!any) return false;
    lexer->mark_end(lexer);
    lexer->result_symbol = STRING_CONTENT;
    return true;
}

// Whether the next `hashes` characters are `#`s, advancing past them.
static bool take_hashes(TSLexer *lexer, uint8_t hashes) {
    for (uint8_t i = 0; i < hashes; i++) {
        if (lexer->lookahead != '#') return false;
        advance(lexer);
    }
    return true;
}

// Advances past a run of `c`s, as `###` or `>>`, and returns how many there were.
static unsigned take_run(TSLexer *lexer, int32_t c) {
    unsigned n = 0;
    while (lexer->lookahead == c) {
        advance(lexer);
        n++;
    }
    return n;
}

// Inside a raw string: its text, an interpolation's start, or its end. As in the compiler, a
// `"` and the string's `#`s end it unless a `{` follows, which makes them a quote and an
// interpolation, as in `#"f("#{x}")"#`. An interpolation starts at the last of a run of `#`s, so
// `###{y}` in a `##"` string is a `#` and then `##{y}`. A token can't end at a point the lexer
// has passed, so text stops before a `"` or `#` that may be one of these, and the next call looks.
static bool scan_raw_string(Scanner *s, TSLexer *lexer, const bool *valid) {
    RawString top = s->stack[s->depth - 1];
    bool any = false;
    for (;;) {
        if (lexer->eof(lexer)) break;
        int32_t c = lexer->lookahead;
        if (c == '\n' && !top.block) break;
        if (c == '"' && any) {
            lexer->mark_end(lexer);
            advance(lexer);
            if (take_hashes(lexer, top.hashes)) {
                lexer->result_symbol = RAW_STRING_CONTENT;
                return true;
            }
            continue;
        }
        if (c == '"') {
            advance(lexer);
            lexer->mark_end(lexer);
            if (take_hashes(lexer, top.hashes)) {
                if (lexer->lookahead == '{') {
                    lexer->result_symbol = RAW_STRING_CONTENT;
                    return true;
                }
                if (!valid[RAW_STRING_END]) return false;
                lexer->mark_end(lexer);
                s->depth--;
                lexer->result_symbol = RAW_STRING_END;
                return true;
            }
            any = true;
            continue;
        }
        if (c == '#' && any) {
            lexer->mark_end(lexer);
            if (take_run(lexer, '#') >= top.hashes && lexer->lookahead == '{') {
                lexer->result_symbol = RAW_STRING_CONTENT;
                return true;
            }
            continue;
        }
        if (c == '#') {
            advance(lexer);
            lexer->mark_end(lexer);
            unsigned run = 1 + take_run(lexer, '#');
            if (run >= top.hashes && lexer->lookahead == '{') {
                if (run > top.hashes) {
                    lexer->result_symbol = RAW_STRING_CONTENT;
                    return true;
                }
                if (!valid[RAW_INTERPOLATION_START]) return false;
                advance(lexer);
                lexer->mark_end(lexer);
                lexer->result_symbol = RAW_INTERPOLATION_START;
                return true;
            }
            any = true;
            continue;
        }
        advance(lexer);
        any = true;
    }
    if (!any) return false;
    lexer->mark_end(lexer);
    lexer->result_symbol = RAW_STRING_CONTENT;
    return true;
}

// At a `#`: `#"`, `##"` and so on, which start a raw string.
static bool scan_raw_string_start(Scanner *s, TSLexer *lexer) {
    unsigned hashes = 0;
    while (lexer->lookahead == '#') {
        advance(lexer);
        hashes++;
    }
    if (lexer->lookahead != '"' || hashes > 255 || s->depth >= MAX_DEPTH) return false;
    advance(lexer);
    lexer->mark_end(lexer);
    while (lexer->lookahead == '\r') advance(lexer);
    s->stack[s->depth].hashes = (uint8_t)hashes;
    s->stack[s->depth].block = lexer->lookahead == '\n';
    s->depth++;
    lexer->result_symbol = RAW_STRING_START;
    return true;
}

// --- generic arguments ----------------------------------------------------------------------

// The words that can appear inside generic arguments, as `fn(mut T) -> R` and `*const T` do.
// Any other keyword means the `<` compares, as in `i<n and j>0`.
static bool keyword_ends_generics(const char *w, unsigned n) {
    static const char *const keywords[] = {
        "and", "break", "checkout", "continue", "else", "enum", "fail", "false", "for", "if", "impl",
        "import", "in", "interface", "let", "loop", "match", "module", "none", "not", "or", "parallel",
        "pub", "return", "self", "struct", "true", "try", "type", "var", "while",
    };
    for (unsigned i = 0; i < sizeof keywords / sizeof keywords[0]; i++) {
        if (strlen(keywords[i]) == n && memcmp(keywords[i], w, n) == 0) return true;
    }
    return false;
}

// At a `<` that touches the name before it: whether generic arguments follow, which they do
// when types and a matching `>` come before anything a type can't hold, as the compiler's
// `generic_args_ahead` decides.
static bool scan_generic_open(TSLexer *lexer) {
    advance(lexer);  // `<`
    lexer->mark_end(lexer);
    if (lexer->lookahead == '<' || lexer->lookahead == '=') return false;  // `<<`, `<=`
    int depth = 1;
    for (unsigned steps = 0; steps < 1024; steps++) {
        int32_t c = lexer->lookahead;
        if (lexer->eof(lexer)) return false;
        if (is_ident_start(c)) {
            char word[16];
            unsigned n = 0;
            while (is_ident_char(lexer->lookahead)) {
                if (n < sizeof word) word[n] = (char)lexer->lookahead;
                n++;
                advance(lexer);
            }
            if (n <= sizeof word && keyword_ends_generics(word, n)) return false;
            continue;
        }
        if (c >= '0' && c <= '9') {
            while (is_ident_char(lexer->lookahead)) advance(lexer);
            continue;
        }
        switch (c) {
            case '<':
                depth++;
                break;
            case '>': {
                // The compiler's lexer reads `>>` and `>>>` as one token each, which close two
                // and three levels, so `x<y>>z` compares. One that ends in `=`, as in `a<b>=c`,
                // isn't a `>` at all.
                unsigned run = take_run(lexer, '>');
                bool eq = lexer->lookahead == '=';
                while (run > 0) {
                    unsigned token = run < 3 ? run : 3;
                    run -= token;
                    if (run == 0 && eq) return false;
                    depth -= (int)token;
                    if (depth == 0) {
                        lexer->result_symbol = GENERIC_OPEN;
                        return true;
                    }
                    if (depth < 0) return false;
                }
                continue;
            }
            case '-':
                advance(lexer);
                if (lexer->lookahead != '>') return false;
                break;
            case '"':
                // `extern "C" fn(...)`
                advance(lexer);
                while (lexer->lookahead != '"') {
                    if (lexer->lookahead == '\n' || lexer->eof(lexer)) return false;
                    advance(lexer);
                }
                break;
            case ' ': case '\t': case '.': case ',': case '?': case '(': case ')': case '[': case ']':
            case ';': case '*': case '!':
                break;
            default:
                return false;
        }
        advance(lexer);
    }
    return false;
}

// --- the scanner ----------------------------------------------------------------------------

bool tree_sitter_calx_external_scanner_scan(void *payload, TSLexer *lexer, const bool *valid) {
    Scanner *s = (Scanner *)payload;

    // During error recovery every token is valid, and none of these is worth guessing at.
    if (valid[ERROR_SENTINEL]) return false;

    // Inside a string, the text comes first, spaces and all.
    if (valid[STRING_CONTENT] && !valid[RAW_STRING_CONTENT]) {
        return scan_string_content(lexer);
    }
    if ((valid[RAW_STRING_CONTENT] || valid[RAW_INTERPOLATION_START] || valid[RAW_STRING_END]) && s->depth > 0) {
        return scan_raw_string(s, lexer, valid);
    }

    if (valid[GENERIC_OPEN] && lexer->lookahead == '<') {
        return scan_generic_open(lexer);
    }

    while (is_space(lexer->lookahead)) skip(lexer);

    if (lexer->lookahead == '\n') {
        if (valid[NEWLINE]) {
            advance(lexer);
            lexer->mark_end(lexer);
            if (else_follows(lexer)) return false;
            lexer->result_symbol = NEWLINE;
            return true;
        }
        while (is_space(lexer->lookahead) || lexer->lookahead == '\n') skip(lexer);
    }

    if (lexer->lookahead == '#' && valid[RAW_STRING_START]) {
        return scan_raw_string_start(s, lexer);
    }

    if (valid[STRING_PREFIX] && is_ident_start(lexer->lookahead)) {
        while (is_ident_char(lexer->lookahead)) advance(lexer);
        if (lexer->lookahead != '"') return false;
        lexer->mark_end(lexer);
        lexer->result_symbol = STRING_PREFIX;
        return true;
    }

    return false;
}
