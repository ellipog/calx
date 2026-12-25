// JSON, and the messages an editor and `calx lsp` send each other: JSON-RPC over standard input
// and output, as the Language Server Protocol frames them.
#pragma once

#include <cstdint>
#include <cstdio>
#include <initializer_list>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

namespace calx {

class Json {
public:
    enum class Kind : std::uint8_t { null, boolean, number, string, array, object };
    using Member = std::pair<std::string, Json>;

    Json() = default;
    Json(std::nullptr_t) {}
    Json(bool b) : kind_(Kind::boolean), bool_(b) {}
    Json(int n) : kind_(Kind::number), number_(n) {}
    Json(std::uint32_t n) : kind_(Kind::number), number_(n) {}
    Json(double n) : kind_(Kind::number), number_(n) {}
    Json(const char* s) : kind_(Kind::string), string_(s) {}
    Json(std::string s) : kind_(Kind::string), string_(std::move(s)) {}
    Json(std::string_view s) : kind_(Kind::string), string_(s) {}
    static Json array(std::vector<Json> items = {});
    static Json object(std::initializer_list<Member> members = {});

    // Reads all of `text`, or gives false.
    static bool parse(std::string_view text, Json& out);
    void write(std::string& out) const;

    Kind kind() const { return kind_; }
    bool is_null() const { return kind_ == Kind::null; }
    bool is_string() const { return kind_ == Kind::string; }
    // What it holds, or an empty value when it's of another kind, so a message that leaves a
    // member out reads as one without it.
    bool truth() const { return kind_ == Kind::boolean && bool_; }
    std::uint32_t index() const;
    const std::string& text() const { return string_; }
    const std::vector<Json>& items() const { return items_; }
    const Json& operator[](std::string_view name) const;

    void push(Json v) { items_.push_back(std::move(v)); }
    void set(std::string name, Json v) { members_.emplace_back(std::move(name), std::move(v)); }

private:
    Kind kind_ = Kind::null;
    bool bool_ = false;
    double number_ = 0;
    std::string string_;
    std::vector<Json> items_;
    std::vector<Member> members_;
};

// Reads one message, or gives false at the end of the input or when its header isn't one.
bool read_message(std::FILE* in, std::string& body);
void write_message(std::FILE* out, const Json& message);

// A `file:` URI's path, or an empty one for any other, and a path's URI.
std::string path_of_uri(std::string_view uri);
std::string uri_of_path(const std::string& path);

}  // namespace calx
