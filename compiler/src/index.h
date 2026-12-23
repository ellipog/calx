// What an editor knows about one file (`calx lsp`): its errors, and for each name in it, what the
// name is and where it's defined. It holds text and places rather than the checked program, which
// is freed as soon as this is made from it, so an open file costs little memory.
#pragma once

#include <cstdint>
#include <string>
#include <string_view>
#include <unordered_map>
#include <vector>

#include "check.h"
#include "source.h"

namespace calx {

struct TextPosition {
    std::uint32_t line = 0, character = 0;  // from 0, and in UTF-16 units, as editors count
    bool operator==(const TextPosition&) const = default;
};

struct TextRange {
    TextPosition begin, end;
    bool operator==(const TextRange&) const = default;
};

// A place in a file, or nowhere, with an empty path, for what's built in.
struct Place {
    std::string path;
    TextRange range;
};

enum class NamedKind : std::uint8_t {
    module, struct_, enum_, interface, alias, type_parameter, parameter, variable, field, variant, constant, function, method,
    builtin_type, builtin_function,
};

// Something names in the file stand for.
struct Named {
    NamedKind kind;
    std::string name;
    std::string code;   // how it's declared, as Calx
    std::string where;  // the module it's in, when that's another
    std::string doc;    // Markdown
    Place at;
    // Why an editor can't rename it, or null when it can.
    const char* fixed = nullptr;
    // Only code in this file can name it.
    bool local = false;
};

// One place a name is written.
struct NameUse {
    std::uint32_t begin = 0, end = 0;
    std::uint32_t named = 0;    // in `Index::named`
    bool declares = false;
    // `x` in `Point { x }`, which names a field and a local at once: this is the use as the field.
    bool shorthand = false;
};

struct FileProblem {
    Severity severity = Severity::error;
    TextRange range;
    std::string message;
    std::vector<std::pair<Place, std::string>> notes;
};

// A type the code leaves out, shown after the name at `at`.
struct TypeHint {
    std::uint32_t at = 0;
    std::string type;
};

struct OutlineItem {
    std::string name, detail;
    NamedKind kind;
    Span span, name_span;
    std::vector<OutlineItem> inside;
};

struct Index {
    std::vector<Named> named;
    std::vector<NameUse> uses;  // in the order they're written
    std::vector<TypeHint> hints;
    std::vector<OutlineItem> outline;
    std::vector<FileProblem> problems;
    std::string root;                // the folder its modules' names start from
    std::vector<std::string> files;  // the others it was checked with, by `Sources::open_key`
    std::size_t size = 0;  // of the text of all of them and the file's own, in bytes

    // The use of a name at `offset`, or just before it, or null.
    const NameUse* at(std::uint32_t offset) const;
};

struct IndexRequest {
    std::string path;
    std::string text;
    const std::unordered_map<std::string, std::string>* open = nullptr;  // see `Sources::use_open`
    // The name put at the cursor to ask what could be there, or empty.
    std::string marker;
};

// Something that could be written at the cursor, with what an editor shows about it.
struct Suggestion {
    Candidate::Kind kind;
    std::string name, detail, doc;
    bool called = false;       // a function
    bool takes = false;        // which takes arguments
    bool imported = false;     // from another module, by an import
    bool builtin = false;
};

struct Suggestions {
    Completion::Place place = Completion::Place::none;
    std::vector<Suggestion> list;
};

// Reads and checks the file with everything it imports, as `calx check` does.
Index index_file(const IndexRequest& request);

// How many syntax errors `text` has, reading only it.
std::size_t syntax_errors(const std::string& path, const std::string& text);

// What could be written where `request.marker` is in its text.
Suggestions suggest(const IndexRequest& request);

// The names module `path`, written as in an import, gives to one, or nothing if there's no such
// module.
std::vector<Suggestion> module_names(const IndexRequest& request, const std::string& path);

}  // namespace calx
