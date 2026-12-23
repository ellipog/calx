#include "cursor.h"

#include <cctype>

namespace calx {

namespace {

bool word_char(char c) { return std::isalnum(static_cast<unsigned char>(c)) || c == '_' || static_cast<unsigned char>(c) >= 0x80; }

// How many `#`s are at `i`.
std::uint32_t hashes_at(std::string_view s, std::uint32_t i) {
    std::uint32_t n = 0;
    while (i + n < s.size() && s[i + n] == '#') n++;
    return n;
}

}  // namespace

Cursor cursor_at(std::string_view text, std::uint32_t offset) {
    Cursor c;
    std::string_view s = text;
    auto end = static_cast<std::uint32_t>(offset < s.size() ? offset : s.size());
    auto& open = c.open;
    for (std::uint32_t i = 0; i < end;) {
        char ch = s[i];
        if (ch == '\n') {
            // One that's really a comparison ends here at the latest.
            while (!open.empty() && open.back().kind == '<') open.pop_back();
            // A string that isn't a block ends with its line, and what's open in it with it.
            for (std::size_t k = 0; k < open.size(); k++) {
                if (open[k].kind == '"' || (open[k].kind == '#' && !open[k].block)) {
                    open.resize(k);
                    break;
                }
            }
            i++;
            continue;
        }
        if (!open.empty() && open.back().kind == '"') {
            if (ch == '\\') {
                i += 2;
                continue;
            }
            if (ch == '"') open.pop_back();
            else if (ch == '{') open.push_back({'$', i});
            i++;
            continue;
        }
        if (!open.empty() && open.back().kind == '#') {
            std::uint32_t n = open.back().hashes;
            if (ch == '"' && hashes_at(s, i + 1) >= n && !(i + 1 + n < s.size() && s[i + 1 + n] == '{')) {
                // The cursor can be among the `#`s that end it.
                if (i + 1 + n > end) break;
                open.pop_back();
                i += 1 + n;
                continue;
            }
            if (ch == '#') {
                std::uint32_t h = hashes_at(s, i);
                if (h >= n && i + h < s.size() && s[i + h] == '{') {
                    if (i + h >= end) break;
                    open.push_back({'$', i + h});
                    i += h + 1;
                } else {
                    i += h;
                }
                continue;
            }
            i++;
            continue;
        }
        if (ch == '/' && i + 1 < s.size() && s[i + 1] == '/') {
            std::size_t stop = s.find('\n', i);
            if (stop == std::string_view::npos) stop = s.size();
            if (end > i + 1 && end <= stop) {
                c.comment = true;
                return c;
            }
            i = static_cast<std::uint32_t>(stop);
            continue;
        }
        if (ch == '\'') {
            std::uint32_t k = i + 1;
            if (k < s.size() && s[k] == '\\') k += 2;
            while (k < s.size() && s[k] != '\'' && s[k] != '\n') k++;
            if (k < s.size() && s[k] == '\'') k++;
            if (k > end) {
                c.char_literal = true;
                return c;
            }
            i = k;
            continue;
        }
        if (ch == '#') {
            std::uint32_t h = hashes_at(s, i);
            if (i + h < s.size() && s[i + h] == '"') {
                std::uint32_t after = i + h + 1;
                if (after < s.size() && s[after] == '\r') after++;
                open.push_back({'#', i, h, after < s.size() && s[after] == '\n'});
                i += h + 1;
            } else {
                i += h;
            }
            continue;
        }
        if (ch == '"') {
            open.push_back({'"', i});
        } else if (ch == '(' || ch == '[' || ch == '{') {
            open.push_back({ch, i});
        } else if (ch == '<' && i > 0 && word_char(s[i - 1]) && !(i + 1 < s.size() && (s[i + 1] == ' ' || s[i + 1] == '=' || s[i + 1] == '<'))) {
            open.push_back({'<', i});  // `calx fmt` puts a space before a comparison's
        } else if (ch == '>' && !open.empty() && open.back().kind == '<' && s[i - 1] != '-' && s[i - 1] != '=') {
            open.pop_back();
        } else if (ch == ')' || ch == ']' || ch == '}') {
            // One that closes nothing, or skips one never closed, as an unfinished line leaves.
            for (std::size_t k = open.size(); k-- > 0;) {
                char o = open[k].kind;
                if (o == '"' || o == '#') break;
                bool closes = ch == ')' ? o == '(' : ch == ']' ? o == '[' : o == '{' || o == '$';
                if (closes) {
                    open.resize(k);
                    break;
                }
                if (o == '$') break;
            }
        } else if (ch == ',' && !open.empty()) {
            open.back().commas++;
        }
        i++;
    }
    return c;
}

Word word_at(std::string_view text, std::uint32_t offset) {
    Word w{offset, offset};
    while (w.begin > 0 && word_char(text[w.begin - 1])) w.begin--;
    while (w.end < text.size() && word_char(text[w.end])) w.end++;
    return w;
}

std::vector<std::string> marked_texts(std::string_view text, Word word, std::string_view marker) {
    std::vector<std::string> out;
    std::string before(text.substr(0, word.begin));
    before += marker;
    out.push_back(before + std::string(text.substr(word.end)));

    std::size_t line = text.rfind('\n', word.begin == 0 ? 0 : word.begin - 1);
    line = line == std::string_view::npos || word.begin == 0 ? 0 : line + 1;
    std::size_t next = text.find('\n', word.end);
    if (next == std::string_view::npos) next = text.size();
    std::string_view rest = text.substr(next);
    std::string closed = before, sized;  // `sized` is with `[u32` as an array's type
    Cursor c = cursor_at(text, word.begin);
    for (std::size_t k = c.open.size(); k-- > 0 && c.open[k].at >= line;) {
        const OpenBracket& b = c.open[k];
        if (b.kind == '(') closed += ')';
        else if (b.kind == '[' && c.open.size() == k + 1) sized = closed + "; 1]", closed += ']';
        else if (b.kind == '[') closed += ']';
        else if (b.kind == '<') closed += '>';
        else if (b.kind == '"') closed += '"';
        else if (b.kind == '#') closed += '"' + std::string(b.hashes, '#');
        else closed += '}';
        if (!sized.empty() && b.kind != '[') sized += closed.back();
    }
    std::string finished = closed + std::string(rest);
    if (finished != out[0]) out.push_back(std::move(finished));
    // `for x in xs.` and `fn f(a: `, which need a block or the start of the one that follows,
    // `let x: `, which needs a value, and `Red`, which needs the rest of its arm.
    for (const char* end : {" {}", " {", " = 0", " => 0,", " {},", ","}) out.push_back(closed + end + std::string(rest));
    if (!sized.empty()) out.push_back(sized + " = 0" + std::string(rest));
    // In the middle of a line with more after it, a statement of its own.
    out.push_back(closed + "\n" + std::string(text.substr(word.end)));
    return out;
}

std::vector<Declared> declared_in(std::string_view text) {
    std::vector<Declared> out;
    static constexpr std::string_view kKinds[] = {"fn", "struct", "enum", "interface", "const", "type"};
    // The top level starts at the start of a line, as `calx fmt` writes it, so nothing inside a
    // function or a string's lines needs reading.
    for (std::size_t i = 0; i < text.size();) {
        std::size_t line = i;
        std::size_t stop = text.find('\n', i);
        if (stop == std::string_view::npos) stop = text.size();
        auto word = [&]() {
            while (i < stop && text[i] == ' ') i++;
            std::size_t from = i;
            while (i < stop && word_char(text[i])) i++;
            return text.substr(from, i - from);
        };
        if (line < stop && word_char(text[line])) {
            Declared d;
            std::string_view w = word();
            if (w == "pub") {
                d.is_pub = true;
                w = word();
            }
            if (w == "unsafe") w = word();
            for (std::string_view k : kKinds) {
                if (w != k) continue;
                d.kind = k;
                std::string_view name = word();
                d.name = std::string(name);
                d.at = static_cast<std::uint32_t>(i - name.size());
                if (!name.empty()) out.push_back(std::move(d));
                break;
            }
        }
        i = stop + 1;
    }
    return out;
}

}  // namespace calx
