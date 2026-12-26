#include "source.h"
#include "term.h"
#include "toolchain.h"

#include <algorithm>
#include <cstdio>
#include <cstring>
#include <filesystem>

namespace calx {

bool has_bom(std::string_view text) { return text.size() >= 3 && text.compare(0, 3, "\xEF\xBB\xBF") == 0; }

SourceFile::SourceFile(std::string p, std::string t) : path(std::move(p)), text(std::move(t)) {
    // The first line starts after a byte order mark, which the lexer skips, so its columns are
    // counted as editors count them, which don't show one.
    line_starts.push_back(has_bom(text) ? 3 : 0);
    // memchr finds each line end many bytes at a time, which counts for a table of hundreds of KB.
    const char* begin = text.data();
    const char* end = begin + text.size();
    for (const char* p = begin; p < end;) {
        const void* nl = std::memchr(p, '\n', static_cast<std::size_t>(end - p));
        if (!nl) break;
        p = static_cast<const char*>(nl) + 1;
        line_starts.push_back(static_cast<std::uint32_t>(p - begin));
    }
}

std::pair<std::uint32_t, std::uint32_t> SourceFile::position(std::uint32_t offset) const {
    auto it = std::upper_bound(line_starts.begin(), line_starts.end(), offset);
    auto line = static_cast<std::uint32_t>(it - line_starts.begin());
    if (line == 0) return {1, 1};  // in the byte order mark
    return {line, offset - line_starts[line - 1] + 1};
}

std::pair<std::uint32_t, std::uint32_t> SourceFile::editor_position(std::uint32_t offset) const {
    if (offset < line_starts[0]) return {0, 0};
    auto [line, col] = position(offset);
    std::uint32_t units = 0;
    for (std::uint32_t i = line_starts[line - 1]; i < offset && i < text.size(); i++) {
        auto b = static_cast<unsigned char>(text[i]);
        if ((b & 0xC0) == 0x80) continue;  // a continuation byte
        units += b >= 0xF0 ? 2 : 1;        // outside the BMP, UTF-16 needs a surrogate pair
    }
    (void)col;
    return {line - 1, units};
}

std::uint32_t SourceFile::offset_of(std::uint32_t line, std::uint32_t character) const {
    if (line >= line_starts.size()) return static_cast<std::uint32_t>(text.size());
    std::uint32_t at = line_starts[line];
    for (std::uint32_t units = 0; units < character && at < text.size() && text[at] != '\n' && text[at] != '\r';) {
        units += static_cast<unsigned char>(text[at]) >= 0xF0 ? 2 : 1;
        at++;
        while (at < text.size() && (static_cast<unsigned char>(text[at]) & 0xC0) == 0x80) at++;
    }
    return at;
}

std::string_view SourceFile::line_text(std::uint32_t line) const {
    std::uint32_t begin = line_starts[line - 1];
    std::uint32_t end = line < line_starts.size() ? line_starts[line] : static_cast<std::uint32_t>(text.size());
    while (end > begin && (text[end - 1] == '\n' || text[end - 1] == '\r')) end--;
    return std::string_view(text).substr(begin, end - begin);
}

std::string Sources::open_key(const std::string& path) {
    std::string key = std::filesystem::path(path).lexically_normal().generic_string();
#ifdef _WIN32
    for (char& c : key) {
        if (c >= 'A' && c <= 'Z') c = static_cast<char>(c + 32);
    }
#endif
    return key;
}

bool Sources::read(const std::string& path, std::string& out) const {
    if (open_ && !open_->empty()) {
        if (auto it = open_->find(open_key(path)); it != open_->end()) {
            out = it->second;
            return true;
        }
    }
    return read_file(path, out);
}

std::uint32_t Sources::load(const std::string& path) {
    std::string text;
    if (!read(path, text)) return 0;
    loaded_.push_back(path);
    return add(path, std::move(text));
}

std::uint32_t Sources::add(std::string path, std::string text) {
    files_.push_back(std::make_unique<SourceFile>(std::move(path), std::move(text)));
    return static_cast<std::uint32_t>(files_.size());
}

std::uint32_t Sources::adopt_loaded(std::unique_ptr<SourceFile> sf) {
    loaded_.push_back(sf->path);
    files_.push_back(std::move(sf));
    return static_cast<std::uint32_t>(files_.size());
}

std::uint32_t Sources::add_generated(std::string path, std::string text, Span at, std::string why) {
    std::uint32_t id = add(std::move(path), std::move(text));
    generated_ = true;
    files_.back()->generated_at = at;
    files_.back()->generated_by = std::move(why);
    return id;
}

void Diagnostics::add(Severity severity, Span span, std::string message) {
    if (severity == Severity::error) errors_++;
    list_.push_back(Diagnostic{severity, span, std::move(message), {}});
    // Code an attribute generated says where it came from, back to code someone wrote.
    for (std::uint32_t file = span.file; file != 0;) {
        const SourceFile& f = sources_.file(file);
        if (f.generated_at.file == 0) break;
        list_.back().notes.emplace_back(f.generated_at, f.generated_by);
        file = f.generated_at.file;
    }
}

void Diagnostics::note(Span span, std::string message) {
    if (!list_.empty()) list_.back().notes.emplace_back(span, std::move(message));
}

void Diagnostics::adopt(Diagnostics&& other) {
    errors_ += other.errors_;
    for (Diagnostic& d : other.list_) list_.push_back(std::move(d));
    other.list_.clear();
    other.errors_ = 0;
}

// The colour a severity's label and caret are in.
static const char* tone(Severity s) {
    switch (s) {
        case Severity::error: return "\x1b[1;31m";
        case Severity::warning: return "\x1b[1;33m";
        case Severity::note: break;
    }
    return term::err().truecolor ? "\x1b[1;38;2;68;102;238m" : "\x1b[1;94m";
}

std::string Diagnostics::excerpt(Span span, bool color, Severity severity) const {
    if (span.file == 0) return {};
    const SourceFile& f = sources_.file(span.file);
    auto [line, col] = f.position(span.begin);
    std::string_view text = f.line_text(line);
    // In colour, ` 12 â”‚ ` before the line, and `    â”‚ ` before the caret; otherwise two spaces.
    std::string gutter = "  ", blank = "  ";
    if (color) {
        std::string number = std::to_string(line);
        std::string pad(number.size() < 3 ? 3 - number.size() : 0, ' ');
        gutter = "\x1b[90m" + pad + number + " \xE2\x94\x82\x1b[0m ";
        blank = "\x1b[90m" + std::string(pad.size() + number.size(), ' ') + " \xE2\x94\x82\x1b[0m ";
    }
    std::string out = gutter;
    out += text;
    out += "\n" + blank;
    // A column for each character, not each byte, so the caret is under what it points at after
    // letters outside ASCII.
    auto lead = [](char c) { return (static_cast<unsigned char>(c) & 0xC0) != 0x80; };
    for (std::uint32_t i = 1; i < col && i <= text.size(); i++) {
        if (lead(text[i - 1])) out += text[i - 1] == '\t' ? '\t' : ' ';
    }
    // Underline to the end of the span, but no further than the end of its first line.
    std::uint32_t width = 1;
    if (span.end > span.begin) {
        std::uint32_t line_end = f.line_starts[line - 1] + static_cast<std::uint32_t>(text.size());
        std::uint32_t chars = 0;
        for (std::uint32_t i = span.begin; i < std::min(span.end, line_end); i++) chars += lead(f.text[i]);
        width = std::max<std::uint32_t>(1, chars);
    }
    if (color) out += tone(severity);
    out += '^';
    out.append(width - 1, '~');
    if (color) out += "\x1b[0m";
    out += '\n';
    return out;
}

static const char* label(Severity s) {
    switch (s) {
        case Severity::error: return "error";
        case Severity::warning: return "warning";
        case Severity::note: return "note";
    }
    return "error";
}

std::string Diagnostics::format(const Diagnostic& d, bool color) const {
    auto where = [&](Span span) {
        if (span.file == 0) return std::string("calx: ");
        const SourceFile& f = sources_.file(span.file);
        auto [line, col] = f.position(span.begin);
        std::string at = f.path + ":" + std::to_string(line) + ":" + std::to_string(col) + ":";
        return (color ? term::bold(term::err(), at) : at) + " ";
    };
    auto head = [&](Severity s) {
        std::string h;
        if (color) h += tone(s);
        h += label(s);
        h += ':';
        if (color) h += "\x1b[0m";
        return h;
    };
    auto text = [&](const std::string& msg) { return color ? term::code(term::err(), msg, true) : msg; };
    std::string out = where(d.span) + head(d.severity) + " " + text(d.message) + "\n" + excerpt(d.span, color, d.severity);
    for (const auto& [span, msg] : d.notes) {
        out += where(span) + head(Severity::note) + " " + text(msg) + "\n" + excerpt(span, color, Severity::note);
    }
    return out;
}

// In source order, whichever stage found them, so the lexer's errors don't jump ahead.
std::vector<const Diagnostic*> Diagnostics::sorted() const {
    std::vector<const Diagnostic*> out;
    for (const auto& d : list_) out.push_back(&d);
    std::stable_sort(out.begin(), out.end(), [](const Diagnostic* a, const Diagnostic* b) {
        if (a->span.file != b->span.file) return a->span.file < b->span.file;
        return a->span.begin < b->span.begin;
    });
    return out;
}

std::string Diagnostics::format_all(bool color) const {
    std::string out;
    for (const Diagnostic* d : sorted()) out += format(*d, color);
    return out;
}

void Diagnostics::print(std::FILE* out, bool color) const {
    std::string s = format_all(color);
    std::fputs(s.c_str(), out);
}

std::size_t utf8_error(std::string_view s) {
    const auto* p = reinterpret_cast<const unsigned char*>(s.data());
    std::size_t i = 0, n = s.size();
    while (i < n) {
        if (p[i] < 0x80) {
            // Eight at a time, as nearly all of a source is ASCII.
            std::uint64_t word;
            while (n - i >= 8 && (std::memcpy(&word, p + i, 8), (word & 0x8080808080808080u) == 0)) i += 8;
            while (i < n && p[i] < 0x80) i++;
            continue;
        }
        std::size_t len = p[i] >= 0xF0 ? 4 : p[i] >= 0xE0 ? 3 : 2;
        if (p[i] < 0xC2 || p[i] > 0xF4 || n - i < len) return i;
        for (std::size_t k = 1; k < len; k++) {
            if ((p[i + k] & 0xC0) != 0x80) return i;
        }
        unsigned char next = p[i + 1];
        if ((p[i] == 0xE0 && next < 0xA0) || (p[i] == 0xED && next > 0x9F) || (p[i] == 0xF0 && next < 0x90) ||
            (p[i] == 0xF4 && next > 0x8F)) {
            return i;
        }
        i += len;
    }
    return std::string_view::npos;
}

std::string json_string(std::string_view s) {
    std::string out = "\"";
    std::size_t bad = utf8_error(s);
    for (std::size_t i = 0; i < s.size(); i++) {
        auto c = static_cast<unsigned char>(s[i]);
        if (i == bad) {
            out += "\xEF\xBF\xBD";
            bad = utf8_error(s.substr(i + 1));
            if (bad != std::string_view::npos) bad += i + 1;
            continue;
        }
        if (c == '"' || c == '\\') {
            out += '\\';
            out += static_cast<char>(c);
        } else if (c == '\n') {
            out += "\\n";
        } else if (c == '\t') {
            out += "\\t";
        } else if (c < 0x20) {
            char buf[8];
            std::snprintf(buf, sizeof buf, "\\u%04x", c);
            out += buf;
        } else {
            out += static_cast<char>(c);
        }
    }
    return out + "\"";
}

// A span an editor has something to underline in: an empty one covers the character it's at.
Span Diagnostics::visible(Span span) const {
    if (span.file == 0 || span.end > span.begin) return span;
    const SourceFile& f = sources_.file(span.file);
    span.end = span.begin;
    if (span.end < f.text.size() && f.text[span.end] != '\n' && f.text[span.end] != '\r') {
        span.end++;
        while (span.end < f.text.size() && (static_cast<unsigned char>(f.text[span.end]) & 0xC0) == 0x80) span.end++;
    }
    return span;
}

// `"file": ..., "range": ...` for a span.
std::string Diagnostics::json_location(Span span) const {
    if (span.file == 0) {
        return "\"file\":null,\"range\":{\"start\":{\"line\":0,\"character\":0},\"end\":{\"line\":0,\"character\":0}}";
    }
    const SourceFile& f = sources_.file(span.file);
    std::uint32_t end = visible(span).end;
    auto [l0, c0] = f.editor_position(span.begin);
    auto [l1, c1] = f.editor_position(end);
    auto pos = [](std::uint32_t l, std::uint32_t c) {
        return "{\"line\":" + std::to_string(l) + ",\"character\":" + std::to_string(c) + "}";
    };
    return "\"file\":" + json_string(f.path) + ",\"range\":{\"start\":" + pos(l0, c0) + ",\"end\":" + pos(l1, c1) + "}";
}

// Where an editor shows `d`. It shows one in a file someone wrote, so one in code an attribute
// generated is put on the attribute, with the place in the generated code in `message`.
Span Diagnostics::written_at(const Diagnostic& d, std::string& message) const {
    Span at = d.span;
    message = d.message;
    if (at.file != 0 && sources_.file(at.file).generated_at.file != 0) {
        const SourceFile& g = sources_.file(at.file);
        auto [line, col] = g.position(at.begin);
        message = g.generated_by + ", at " + g.path + ":" + std::to_string(line) + ":" + std::to_string(col) + ": " + message;
        while (sources_.file(at.file).generated_at.file != 0) at = sources_.file(at.file).generated_at;
    }
    return at;
}

std::string Diagnostics::format_json() const {
    std::string out;
    for (const Diagnostic* d : sorted()) {
        std::string message;
        Span at = written_at(*d, message);
        out += "{\"severity\":\"" + std::string(label(d->severity)) + "\"," + json_location(at) +
               ",\"message\":" + json_string(message) + ",\"notes\":[";
        for (std::size_t i = 0; i < d->notes.size(); i++) {
            if (i) out += ',';
            out += "{" + json_location(d->notes[i].first) + ",\"message\":" + json_string(d->notes[i].second) + "}";
        }
        out += "]}\n";
    }
    return out;
}

void Diagnostics::print_json(std::FILE* out) const {
    std::string s = format_json();
    std::fputs(s.c_str(), out);
}

}  // namespace calx
