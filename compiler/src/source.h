// Source files, and the diagnostics that point into them.
#pragma once

#include <cstdio>
#include <memory>
#include <string>
#include <string_view>
#include <unordered_map>
#include <vector>

#include "common.h"

namespace calx {

// Whether text starts with a UTF-8 byte order mark, which a source file may (CLX-206).
bool has_bom(std::string_view text);

struct SourceFile {
    std::string path;       // as given on the command line or found by the module loader
    std::string text;       // the whole file, with a NUL after it
    std::vector<std::uint32_t> line_starts;  // the first is after a byte order mark
    // Code an attribute generated (D124): the attribute it came from, and what to say about it.
    Span generated_at;
    std::string generated_by;

    SourceFile(std::string path, std::string text);

    // 1-based line and column (in bytes) of an offset.
    std::pair<std::uint32_t, std::uint32_t> position(std::uint32_t offset) const;
    // 0-based line and column in UTF-16 code units, as editors count them.
    std::pair<std::uint32_t, std::uint32_t> editor_position(std::uint32_t offset) const;
    // The other way: the offset of a line and column an editor gives, or the nearest there is.
    std::uint32_t offset_of(std::uint32_t line, std::uint32_t character) const;
    std::string_view line_text(std::uint32_t line) const;
};

class Sources {
public:
    // Reads a file: the text an editor has open for it, if `use_open` was given one, or the disk's.
    bool read(const std::string& path, std::string& out) const;
    // Unsaved text, by each file's path as `open_key` gives it, which outlives this (`calx lsp`).
    void use_open(const std::unordered_map<std::string, std::string>* open) { open_ = open; }
    const std::unordered_map<std::string, std::string>* open() const { return open_; }
    // A path with `/`s and without `.` and `..`, and on Windows in lowercase, so one file has one key.
    static std::string open_key(const std::string& path);

    // Reads a file. Returns its id, or 0 if it can't be read.
    std::uint32_t load(const std::string& path);
    std::uint32_t add(std::string path, std::string text);
    // Registers a SourceFile that was read and line-indexed on a worker thread.
    std::uint32_t adopt_loaded(std::unique_ptr<SourceFile> sf);
    // Code an attribute generated, which errors in it say came from `at`.
    std::uint32_t add_generated(std::string path, std::string text, Span at, std::string why);
    const SourceFile& file(std::uint32_t id) const { return *files_[id - 1]; }
    std::uint32_t count() const { return static_cast<std::uint32_t>(files_.size()); }

    // The paths of the files `load` read, and whether an attribute generated any code: what a
    // build's record names (CLX-242).
    const std::vector<std::string>& loaded() const { return loaded_; }
    bool any_generated() const { return generated_; }

private:
    std::vector<std::unique_ptr<SourceFile>> files_;
    std::vector<std::string> loaded_;
    bool generated_ = false;
    const std::unordered_map<std::string, std::string>* open_ = nullptr;
};

// `s` as a JSON string, its quotes included. A byte that isn't UTF-8, which a program's output can hold,
// is U+FFFD in it.
std::string json_string(std::string_view s);

// Where the first byte that isn't UTF-8 is, or npos: one that belongs to no rune, or to one that's cut
// short, written longer than it has to be, a surrogate or past U+10FFFF.
std::size_t utf8_error(std::string_view s);

enum class Severity { error, warning, note };

struct Diagnostic {
    Severity severity;
    Span span;
    std::string message;
    std::vector<std::pair<Span, std::string>> notes;
};

// Collects diagnostics and prints them in the form `path:line:col: error: message`, followed by
// the source line and a caret under the span, the way clang does. In colour, for a terminal, the
// source line has its number in a gutter beside it (CLX-250).
class Diagnostics {
public:
    explicit Diagnostics(const Sources& sources) : sources_(sources) {}

    void error(Span span, std::string message) { add(Severity::error, span, std::move(message)); }
    void warning(Span span, std::string message) { add(Severity::warning, span, std::move(message)); }
    void note(Span span, std::string message);  // attached to the last diagnostic
    void adopt(Diagnostics&& other);

    bool has_errors() const { return errors_ > 0; }
    std::size_t error_count() const { return errors_; }
    const std::vector<Diagnostic>& all() const { return list_; }

    // Prints everything collected so far, in source order.
    void print(std::FILE* out, bool color) const;
    std::string format_all(bool color) const;
    std::string format(const Diagnostic& d, bool color) const;
    // The same, for editors: one JSON object per line (docs/reference/command.md).
    void print_json(std::FILE* out) const;
    std::string format_json() const;
    // The place and the message an editor is given for a diagnostic, and a span it can underline.
    Span written_at(const Diagnostic& d, std::string& message) const;
    Span visible(Span span) const;

private:
    std::vector<const Diagnostic*> sorted() const;
    std::string json_location(Span span) const;

    void add(Severity severity, Span span, std::string message);
    std::string excerpt(Span span, bool color, Severity severity) const;

    const Sources& sources_;
    std::vector<Diagnostic> list_;
    std::size_t errors_ = 0;
};

}  // namespace calx
