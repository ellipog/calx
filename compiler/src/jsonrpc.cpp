#include "jsonrpc.h"

#include <cctype>
#include <cmath>
#include <cstdlib>
#include <cstring>

namespace calx {

namespace {

constexpr int kMaxDepth = 256;
constexpr std::size_t kMaxMessage = std::size_t{256} << 20;

class Reader {
public:
    explicit Reader(std::string_view s) : s_(s) {}

    bool value(Json& out, int depth = 0) {
        if (depth > kMaxDepth) return false;
        space();
        if (at_ >= s_.size()) return false;
        char c = s_[at_];
        if (c == '{') {
            at_++;
            out = Json::object();
            space();
            if (take('}')) return true;
            do {
                std::string name;
                Json v;
                space();
                if (!string(name)) return false;
                space();
                if (!take(':') || !value(v, depth + 1)) return false;
                out.set(std::move(name), std::move(v));
                space();
            } while (take(','));
            return take('}');
        }
        if (c == '[') {
            at_++;
            out = Json::array();
            space();
            if (take(']')) return true;
            do {
                Json v;
                if (!value(v, depth + 1)) return false;
                out.push(std::move(v));
                space();
            } while (take(','));
            return take(']');
        }
        if (c == '"') {
            std::string s;
            if (!string(s)) return false;
            out = Json(std::move(s));
            return true;
        }
        if (word("true")) return out = Json(true), true;
        if (word("false")) return out = Json(false), true;
        if (word("null")) return out = Json(), true;
        std::size_t from = at_;
        while (at_ < s_.size() && (std::isdigit(static_cast<unsigned char>(s_[at_])) || std::strchr("+-.eE", s_[at_]))) at_++;
        if (at_ == from) return false;
        std::string n(s_.substr(from, at_ - from));
        char* end = nullptr;
        double d = std::strtod(n.c_str(), &end);
        if (*end) return false;
        out = Json(d);
        return true;
    }

    bool finished() {
        space();
        return at_ == s_.size();
    }

private:
    void space() {
        while (at_ < s_.size() && (s_[at_] == ' ' || s_[at_] == '\t' || s_[at_] == '\n' || s_[at_] == '\r')) at_++;
    }
    bool take(char c) {
        if (at_ >= s_.size() || s_[at_] != c) return false;
        at_++;
        return true;
    }
    bool word(std::string_view w) {
        if (s_.substr(at_, w.size()) != w) return false;
        at_ += w.size();
        return true;
    }
    bool hex4(std::uint32_t& out) {
        if (at_ + 4 > s_.size()) return false;
        out = 0;
        for (int i = 0; i < 4; i++) {
            char c = s_[at_++];
            int d = c >= '0' && c <= '9' ? c - '0' : c >= 'a' && c <= 'f' ? c - 'a' + 10 : c >= 'A' && c <= 'F' ? c - 'A' + 10 : -1;
            if (d < 0) return false;
            out = out * 16 + static_cast<std::uint32_t>(d);
        }
        return true;
    }
    static void utf8(std::string& out, std::uint32_t c) {
        if (c < 0x80) {
            out += static_cast<char>(c);
        } else if (c < 0x800) {
            out += static_cast<char>(0xC0 | (c >> 6));
            out += static_cast<char>(0x80 | (c & 0x3F));
        } else if (c < 0x10000) {
            out += static_cast<char>(0xE0 | (c >> 12));
            out += static_cast<char>(0x80 | ((c >> 6) & 0x3F));
            out += static_cast<char>(0x80 | (c & 0x3F));
        } else {
            out += static_cast<char>(0xF0 | (c >> 18));
            out += static_cast<char>(0x80 | ((c >> 12) & 0x3F));
            out += static_cast<char>(0x80 | ((c >> 6) & 0x3F));
            out += static_cast<char>(0x80 | (c & 0x3F));
        }
    }
    bool string(std::string& out) {
        if (!take('"')) return false;
        while (at_ < s_.size()) {
            std::size_t plain = at_;
            while (plain < s_.size() && s_[plain] != '"' && s_[plain] != '\\') plain++;
            out.append(s_.substr(at_, plain - at_));
            at_ = plain;
            if (at_ >= s_.size()) return false;
            if (s_[at_++] == '"') return true;
            if (at_ >= s_.size()) return false;
            char c = s_[at_++];
            switch (c) {
                case 'n': out += '\n'; break;
                case 't': out += '\t'; break;
                case 'r': out += '\r'; break;
                case 'b': out += '\b'; break;
                case 'f': out += '\f'; break;
                case 'u': {
                    std::uint32_t u = 0, low = 0;
                    if (!hex4(u)) return false;
                    if (u >= 0xD800 && u < 0xDC00) {
                        std::size_t back = at_;
                        if (take('\\') && take('u') && hex4(low) && low >= 0xDC00 && low < 0xE000) {
                            u = 0x10000 + ((u - 0xD800) << 10) + (low - 0xDC00);
                        } else {
                            at_ = back;
                            u = 0xFFFD;
                        }
                    } else if (u >= 0xDC00 && u < 0xE000) {
                        u = 0xFFFD;  // half of a pair, which UTF-8 can't hold
                    }
                    utf8(out, u);
                    break;
                }
                default: out += c;
            }
        }
        return false;
    }

    std::string_view s_;
    std::size_t at_ = 0;
};

void write_string(std::string& out, std::string_view s) {
    out += '"';
    for (unsigned char c : s) {
        if (c == '"' || c == '\\') {
            out += '\\';
            out += static_cast<char>(c);
        } else if (c < 0x20) {
            char buf[8];
            std::snprintf(buf, sizeof buf, "\\u%04x", c);
            out += buf;
        } else {
            out += static_cast<char>(c);
        }
    }
    out += '"';
}

}  // namespace

Json Json::array(std::vector<Json> items) {
    Json j;
    j.kind_ = Kind::array;
    j.items_ = std::move(items);
    return j;
}

Json Json::object(std::initializer_list<Member> members) {
    Json j;
    j.kind_ = Kind::object;
    j.members_ = members;
    return j;
}

bool Json::parse(std::string_view text, Json& out) {
    Reader r(text);
    return r.value(out) && r.finished();
}

void Json::write(std::string& out) const {
    switch (kind_) {
        case Kind::null: out += "null"; return;
        case Kind::boolean: out += bool_ ? "true" : "false"; return;
        case Kind::number: {
            char buf[32];
            std::snprintf(buf, sizeof buf, number_ == std::floor(number_) && std::fabs(number_) < 1e15 ? "%.0f" : "%.17g", number_);
            out += buf;
            return;
        }
        case Kind::string: write_string(out, string_); return;
        case Kind::array:
            out += '[';
            for (std::size_t i = 0; i < items_.size(); i++) {
                if (i) out += ',';
                items_[i].write(out);
            }
            out += ']';
            return;
        case Kind::object:
            out += '{';
            for (std::size_t i = 0; i < members_.size(); i++) {
                if (i) out += ',';
                write_string(out, members_[i].first);
                out += ':';
                members_[i].second.write(out);
            }
            out += '}';
            return;
    }
}

std::uint32_t Json::index() const {
    if (kind_ != Kind::number || !(number_ > 0)) return 0;
    return number_ >= 4294967295.0 ? 0xFFFFFFFFu : static_cast<std::uint32_t>(number_);
}

const Json& Json::operator[](std::string_view name) const {
    static const Json none;
    for (const Member& m : members_) {
        if (m.first == name) return m.second;
    }
    return none;
}

bool read_message(std::FILE* in, std::string& body) {
    std::size_t length = 0;
    bool known = false;
    for (;;) {
        std::string line;
        int c;
        while ((c = std::fgetc(in)) != EOF && c != '\n') {
            if (line.size() < 1024) line += static_cast<char>(c);
        }
        if (c == EOF) return false;
        if (!line.empty() && line.back() == '\r') line.pop_back();
        if (line.empty()) {
            if (known) break;
            continue;
        }
        std::size_t colon = line.find(':');
        if (colon == std::string::npos) return false;
        std::string name = line.substr(0, colon);
        for (char& ch : name) ch = static_cast<char>(std::tolower(static_cast<unsigned char>(ch)));
        if (name == "content-length") {
            length = static_cast<std::size_t>(std::strtoull(line.c_str() + colon + 1, nullptr, 10));
            known = true;
        }
    }
    if (length > kMaxMessage) return false;
    body.resize(length);
    return std::fread(body.data(), 1, length, in) == length;
}

void write_message(std::FILE* out, const Json& message) {
    std::string body;
    message.write(body);
    std::fprintf(out, "Content-Length: %zu\r\n\r\n", body.size());
    std::fwrite(body.data(), 1, body.size(), out);
    std::fflush(out);
}

std::string path_of_uri(std::string_view uri) {
    if (uri.substr(0, 7) != "file://") return {};
    uri.remove_prefix(7);
    std::string path;
    if (!uri.empty() && uri[0] != '/') path = "//";  // `file://server/share/x`, another machine's file
    auto digit = [](char c) { return c >= '0' && c <= '9' ? c - '0' : c >= 'a' && c <= 'f' ? c - 'a' + 10 : c >= 'A' && c <= 'F' ? c - 'A' + 10 : -1; };
    for (std::size_t i = 0; i < uri.size(); i++) {
        if (uri[i] == '%' && i + 2 < uri.size() && digit(uri[i + 1]) >= 0 && digit(uri[i + 2]) >= 0) {
            path += static_cast<char>(digit(uri[i + 1]) * 16 + digit(uri[i + 2]));
            i += 2;
        } else {
            path += uri[i];
        }
    }
#ifdef _WIN32
    if (path.size() > 2 && path[0] == '/' && std::isalpha(static_cast<unsigned char>(path[1])) && path[2] == ':') path.erase(0, 1);
#endif
    return path;
}

std::string uri_of_path(const std::string& path) {
    std::string out = "file://";
    if (path.size() > 1 && path[1] == ':') out += '/';
    std::size_t from = path.compare(0, 2, "//") == 0 || path.compare(0, 2, "\\\\") == 0 ? 2 : 0;
    for (std::size_t i = from; i < path.size(); i++) {
        auto c = static_cast<unsigned char>(path[i]);
        if (std::isalnum(c) || std::strchr("-._~/:", c)) {
            out += static_cast<char>(c);
#ifdef _WIN32
        } else if (c == '\\') {
            out += '/';
#endif
        } else {
            char buf[4];
            std::snprintf(buf, sizeof buf, "%%%02X", c);
            out += buf;
        }
    }
    return out;
}

}  // namespace calx
