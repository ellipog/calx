// Where an editor's cursor is in Calx source, which may not parse (`calx lsp`): in code, a string
// or a comment, and in which brackets.
#pragma once

#include <cstdint>
#include <string>
#include <string_view>
#include <vector>

namespace calx {

struct OpenBracket {
    // `(`, `[` or `{` in code, `<` for a type's arguments, `"` for a string, `#` for a raw string, and `$` for the braces of
    // an interpolation in one.
    char kind = 0;
    std::uint32_t at = 0;
    std::uint32_t hashes = 0;  // a raw string's
    bool block = false;        // a raw string over several lines
    std::uint32_t commas = 0;  // in it so far, for a call's arguments
};

struct Cursor {
    std::vector<OpenBracket> open;  // the outermost first
    bool comment = false;
    bool char_literal = false;
    bool code() const { return !comment && !char_literal && (open.empty() || (open.back().kind != '"' && open.back().kind != '#')); }
};

// What `offset` in `text` is inside of.
Cursor cursor_at(std::string_view text, std::uint32_t offset);

// The word `offset` is in or at an end of: where it begins and ends, which are the same when
// there's none.
struct Word {
    std::uint32_t begin = 0, end = 0;
};
Word word_at(std::string_view text, std::uint32_t offset);

// Texts to check for what could be written at a word: `text` with `marker` in its place, first as
// it is, and then with the rest of its line made whole, since a line being typed often isn't.
std::vector<std::string> marked_texts(std::string_view text, Word word, std::string_view marker);

// What a file's own text says it declares at its top level, without reading it as a program.
struct Declared {
    std::string name;
    std::string_view kind;  // `fn`, `struct`, `enum`, `interface`, `const` or `type`
    bool is_pub = false;
    std::uint32_t at = 0;  // of the name
};
std::vector<Declared> declared_in(std::string_view text);

}  // namespace calx
