#include "lsp.h"

#include <algorithm>
#include <cctype>
#include <chrono>
#include <condition_variable>
#include <cstdio>
#include <cstdlib>
#include <deque>
#include <exception>
#include <filesystem>
#include <map>
#include <memory>
#include <mutex>
#include <optional>
#include <set>
#include <system_error>
#include <thread>
#include <unordered_map>

#ifdef _WIN32
#include <fcntl.h>
#include <io.h>
#else
#include <unistd.h>
#endif

#include "builtins.h"
#include "cursor.h"
#include "format.h"
#include "index.h"
#include "jsonrpc.h"
#include "lexer.h"
#include "toolchain.h"

namespace calx {

namespace {

namespace fs = std::filesystem;
using Clock = std::chrono::steady_clock;

// How long after a key press a file is checked, so that typing isn't slowed by checks nobody sees,
// and how long after that the other open files that import it are.
constexpr auto kPause = std::chrono::milliseconds(150);
constexpr auto kDependentPause = std::chrono::milliseconds(1000);
// A program with more text than this isn't checked again at each pause in typing in a file it
// imports, only once that's saved or it's asked about: Calcite, with 17 MB, takes 2 GB for a second.
constexpr std::size_t kLargeProgram = 4 << 20;
// The name put at the cursor to ask what could be there. No program has it, and the first letter
// is a lowercase one, as a variable's is.
constexpr const char* kMarker = "calx_cursor_marker_9f3a";
// The most files a search for a name reads as programs, and the most of a folder it looks through.
constexpr std::size_t kMostSearched = 200;
constexpr std::size_t kMostFiles = 20000;

constexpr int kParseError = -32700, kInvalidRequest = -32600, kMethodNotFound = -32601, kInternalError = -32603,
              kNotInitialized = -32002, kRequestFailed = -32803, kCancelled = -32800, kModified = -32801;

// A request that can't be done, and why, for the person at the editor.
struct Refused {
    int code;
    std::string message;
};

Json position(TextPosition p) { return Json::object({{"line", p.line}, {"character", p.character}}); }
Json range(TextRange r) { return Json::object({{"start", position(r.begin)}, {"end", position(r.end)}}); }
Json range_of(const SourceFile& f, std::uint32_t begin, std::uint32_t end) {
    auto [l0, c0] = f.editor_position(begin);
    auto [l1, c1] = f.editor_position(end);
    return range({{l0, c0}, {l1, c1}});
}
Json edit(Json where, std::string text) { return Json::object({{"range", std::move(where)}, {"newText", std::move(text)}}); }

std::string whole_path(const std::string& path) {
    std::error_code ec;
    fs::path p = fs::absolute(fs::path(path), ec);
    return ec ? path : p.lexically_normal().generic_string();
}

std::string file_name(const std::string& path) { return path.substr(path.find_last_of("/\\") + 1); }

bool is_keyword(std::string_view s) {
#define X(name, text) \
    if (s == text) return true;
    CALX_KEYWORDS(X)
#undef X
    return false;
}

bool is_name(std::string_view s) {
    if (s.empty() || std::isdigit(static_cast<unsigned char>(s[0])) || is_keyword(s)) return false;
    return std::all_of(s.begin(), s.end(), [](char c) { return std::isalnum(static_cast<unsigned char>(c)) || c == '_'; });
}

bool has_word(std::string_view text, std::string_view name) {
    auto word = [](char c) { return std::isalnum(static_cast<unsigned char>(c)) || c == '_'; };
    for (std::size_t i = text.find(name); i != std::string_view::npos; i = text.find(name, i + 1)) {
        if ((i == 0 || !word(text[i - 1])) && (i + name.size() >= text.size() || !word(text[i + name.size()]))) return true;
    }
    return false;
}

// The messages an editor sends, read on a thread of their own so that one that takes back a
// request, or changes the file it's about, is seen before the request is worked on.
class Inbox {
public:
    void start(std::FILE* in) {
        std::thread([this, in] {
            std::string body;
            while (read_message(in, body)) {
                Json m;
                bool good = Json::parse(body, m);
                std::lock_guard<std::mutex> lock(mu_);
                queue_.push_back({good, std::move(m)});
                ready_.notify_one();
            }
            std::lock_guard<std::mutex> lock(mu_);
            ended_ = true;
            ready_.notify_one();
        }).detach();
    }

    struct Message {
        bool good = false;
        Json body;
    };

    // The next message, or nothing once `until` has come, or, with `ended`, there'll be no more.
    std::optional<Message> next(std::optional<Clock::time_point> until, bool& ended) {
        std::unique_lock<std::mutex> lock(mu_);
        auto waiting = [&] { return !queue_.empty() || ended_; };
        if (until) ready_.wait_until(lock, *until, waiting);
        else ready_.wait(lock, waiting);
        ended = queue_.empty() && ended_;
        if (queue_.empty()) return std::nullopt;
        Message m = std::move(queue_.front());
        queue_.pop_front();
        return m;
    }

    bool any() {
        std::lock_guard<std::mutex> lock(mu_);
        return !queue_.empty() || ended_;
    }

    // Whether the editor has taken request `id` back since.
    bool cancelled(const Json& id) {
        std::string want;
        id.write(want);
        std::lock_guard<std::mutex> lock(mu_);
        for (const Message& m : queue_) {
            if (m.body["method"].text() != "$/cancelRequest") continue;
            std::string got;
            m.body["params"]["id"].write(got);
            if (got == want) return true;
        }
        return false;
    }

    // Whether a change to the file is waiting, which makes an answer about it out of date.
    bool changes(const std::string& uri) {
        std::lock_guard<std::mutex> lock(mu_);
        for (const Message& m : queue_) {
            if (m.body["method"].text() == "textDocument/didChange" && m.body["params"]["textDocument"]["uri"].text() == uri) return true;
        }
        return false;
    }

private:
    std::mutex mu_;
    std::condition_variable ready_;
    std::deque<Message> queue_;
    bool ended_ = false;
};

// An open file.
struct Document {
    std::string uri, path, key;
    Json version;
    std::unique_ptr<SourceFile> file;
    Index index;
    bool checked = false;  // `index` is of the text as it is
    std::optional<Clock::time_point> due;
};

// What a file on the disk declares, to offer imports of it, and when it was read.
struct Outside {
    fs::file_time_type changed;
    std::vector<std::pair<std::string, std::string>> names;  // each `pub` one, and `fn`, `struct`...
};

struct SignatureAsked {
    std::string uri, before;
    std::vector<Suggestion> found;
};

const char* const kTokenTypes[] = {"namespace", "type", "enum", "interface", "struct", "typeParameter", "parameter", "variable",
                                   "property", "enumMember", "function", "method"};
const char* const kTokenModifiers[] = {"declaration", "readonly", "defaultLibrary"};

int token_type(NamedKind k) {
    switch (k) {
        case NamedKind::module: return 0;
        case NamedKind::alias:
        case NamedKind::builtin_type: return 1;
        case NamedKind::enum_: return 2;
        case NamedKind::interface: return 3;
        case NamedKind::struct_: return 4;
        case NamedKind::type_parameter: return 5;
        case NamedKind::parameter: return 6;
        case NamedKind::variable:
        case NamedKind::constant: return 7;
        case NamedKind::field: return 8;
        case NamedKind::variant: return 9;
        case NamedKind::function:
        case NamedKind::builtin_function: return 10;
        case NamedKind::method: return 11;
    }
    return 7;
}

int symbol_kind(NamedKind k) {
    switch (k) {
        case NamedKind::module: return 2;
        case NamedKind::struct_: return 23;
        case NamedKind::enum_: return 10;
        case NamedKind::interface: return 11;
        case NamedKind::field: return 8;
        case NamedKind::variant: return 22;
        case NamedKind::constant: return 14;
        case NamedKind::method: return 6;
        case NamedKind::type_parameter: return 26;
        case NamedKind::alias:
        case NamedKind::builtin_type: return 5;
        default: return 12;
    }
}

int completion_kind(Candidate::Kind k) {
    switch (k) {
        case Candidate::Kind::local:
        case Candidate::Kind::parameter: return 6;
        case Candidate::Kind::function: return 3;
        case Candidate::Kind::method: return 2;
        case Candidate::Kind::field: return 5;
        case Candidate::Kind::struct_: return 22;
        case Candidate::Kind::enum_: return 13;
        case Candidate::Kind::variant: return 20;
        case Candidate::Kind::interface: return 8;
        case Candidate::Kind::constant: return 21;
        case Candidate::Kind::alias: return 7;
        case Candidate::Kind::type_parameter: return 25;
        case Candidate::Kind::module: return 9;
    }
    return 1;
}

// The parameters of `fn f(a: i32, b: Fn(i32) -> bool) -> T`: where each one's text is in it,
// without `self`, which a call doesn't write.
std::vector<std::pair<std::uint32_t, std::uint32_t>> parameters_in(std::string_view signature) {
    std::vector<std::pair<std::uint32_t, std::uint32_t>> out;
    std::size_t open = signature.find('(');
    if (open == std::string_view::npos) return out;
    int depth = 0;
    std::size_t from = open + 1;
    auto add = [&](std::size_t to) {
        while (from < to && std::isspace(static_cast<unsigned char>(signature[from]))) from++;
        std::string_view one = signature.substr(from, to - from);
        bool self = one == "self" || one == "mut self" || one == "own self";
        if (!one.empty() && !self) out.push_back({static_cast<std::uint32_t>(from), static_cast<std::uint32_t>(to)});
        from = to + 1;
    };
    for (std::size_t i = open; i < signature.size(); i++) {
        char c = signature[i];
        if (c == '(' || c == '[' || c == '{' || c == '<') depth++;
        else if (c == ')' || c == ']' || c == '}' || (c == '>' && signature[i - 1] != '-')) {
            if (--depth == 0) {
                add(i);
                break;
            }
        } else if (c == ',' && depth == 1) {
            add(i);
        }
    }
    return out;
}

class Server {
public:
    Server(std::FILE* in, std::FILE* out) : out_(out) { inbox_.start(in); }

    int run() {
        for (;;) {
            bool ended = false;
            std::optional<Inbox::Message> m = inbox_.next(next_due(), ended);
            if (ended) return shut_down_ ? 0 : 1;
            if (!m) {
                check_due();
                continue;
            }
            if (!m->good) {
                fail(Json(), kParseError, "that isn't JSON");
                continue;
            }
            const Json& method = m->body["method"];
            if (!method.is_string()) continue;  // the answer to a request of ours
            if (method.text() == "exit") return shut_down_ ? 0 : 1;
            handle(m->body);
        }
    }

private:
    // --- messages ----------------------------------------------------------------------------

    void send(Json m) { write_message(out_, m); }

    void notify(const char* method, Json params) {
        send(Json::object({{"jsonrpc", "2.0"}, {"method", method}, {"params", std::move(params)}}));
    }

    void answer(const Json& id, Json result) {
        send(Json::object({{"jsonrpc", "2.0"}, {"id", id}, {"result", std::move(result)}}));
    }

    void fail(const Json& id, int code, const std::string& message) {
        send(Json::object({{"jsonrpc", "2.0"}, {"id", id}, {"error", Json::object({{"code", code}, {"message", message}})}}));
    }

    void handle(const Json& m) {
        const std::string& method = m["method"].text();
        const Json& id = m["id"];
        const Json& params = m["params"];
        bool request = !id.is_null();
        asking_ = id;
        try {
            if (!request) {
                if (initialized_) notification(method, params);
                return;
            }
            if (method == "initialize") return answer(id, initialize(params));
            if (!initialized_) return fail(id, kNotInitialized, "`initialize` comes first");
            if (method == "shutdown") {
                shut_down_ = true;
                return answer(id, Json());
            }
            if (shut_down_) return fail(id, kInvalidRequest, "the server is shutting down");
            if (inbox_.cancelled(id)) return fail(id, kCancelled, "cancelled");
            // What's drawn over a file as it's typed is asked for again after each change, so an
            // answer about the text before one that's waiting is wasted.
            if (inbox_.changes(params["textDocument"]["uri"].text())) return fail(id, kModified, "the file has changed since");
            answer(id, request_result(method, params));
        } catch (const Refused& r) {
            if (request) fail(id, r.code, r.message);
        } catch (const std::exception& e) {
            if (request) fail(id, kInternalError, e.what());
        }
    }

    Json initialize(const Json& params) {
        initialized_ = true;
        const Json& can = params["capabilities"];
        snippets_ = can["textDocument"]["completion"]["completionItem"]["snippetSupport"].truth();
        watches_ = can["workspace"]["didChangeWatchedFiles"]["dynamicRegistration"].truth();
        for (const Json& f : params["workspaceFolders"].items()) folders_.push_back(path_of_uri(f["uri"].text()));
        if (folders_.empty() && params["rootUri"].is_string()) folders_.push_back(path_of_uri(params["rootUri"].text()));
        std::erase(folders_, std::string());
        std::vector<Json> types, modifiers;
        for (const char* t : kTokenTypes) types.push_back(t);
        for (const char* t : kTokenModifiers) modifiers.push_back(t);
        Json c = Json::object({
            {"textDocumentSync", Json::object({{"openClose", true}, {"change", 2}, {"save", true}})},
            {"hoverProvider", true},
            {"definitionProvider", true},
            {"referencesProvider", true},
            {"documentHighlightProvider", true},
            {"documentSymbolProvider", true},
            {"workspaceSymbolProvider", true},
            {"documentFormattingProvider", true},
            {"inlayHintProvider", true},
            {"renameProvider", Json::object({{"prepareProvider", true}})},
            {"codeActionProvider", Json::object({{"codeActionKinds", Json::array({"quickfix"})}})},
            {"completionProvider", Json::object({{"triggerCharacters", Json::array({".", "{", ",", " "})}})},
            {"signatureHelpProvider", Json::object({{"triggerCharacters", Json::array({"(", ","})}})},
            {"semanticTokensProvider",
             Json::object({{"legend", Json::object({{"tokenTypes", Json::array(types)}, {"tokenModifiers", Json::array(modifiers)}})},
                           {"full", true}})},
        });
        return Json::object({{"capabilities", std::move(c)}, {"serverInfo", Json::object({{"name", "calx"}})}});
    }

    void notification(const std::string& method, const Json& params) {
        const std::string& uri = params["textDocument"]["uri"].text();
        if (method == "initialized") {
            if (!watches_) return;
            Json watch = Json::object({{"watchers", Json::array({Json::object({{"globPattern", "**/*.calx"}}),
                                                                Json::object({{"globPattern", "**/calx.toml"}})})}});
            Json one = Json::object({{"id", "files"}, {"method", "workspace/didChangeWatchedFiles"}, {"registerOptions", std::move(watch)}});
            send(Json::object({{"jsonrpc", "2.0"}, {"id", "files"}, {"method", "client/registerCapability"},
                               {"params", Json::object({{"registrations", Json::array({std::move(one)})}})}}));
        } else if (method == "textDocument/didOpen") {
            open(params["textDocument"]);
        } else if (method == "textDocument/didChange") {
            change(uri, params);
        } else if (method == "textDocument/didSave") {
            if (Document* d = find(uri)) changed_outside(d->key);
        } else if (method == "textDocument/didClose") {
            close(uri);
        } else if (method == "workspace/didChangeWatchedFiles") {
            for (const Json& c : params["changes"].items()) {
                std::string key = Sources::open_key(path_of_uri(c["uri"].text()));
                // An open file's text is the editor's, whatever the disk's is.
                if (!texts_.count(key)) changed_outside(key, c["type"].index() != 2);
            }
        }
    }

    Json request_result(const std::string& method, const Json& params) {
        if (method == "workspace/symbol") return workspace_symbols(params["query"].text());
        static const std::string_view kPrefix = "textDocument/";
        std::string what = method.compare(0, kPrefix.size(), kPrefix) == 0 ? method.substr(kPrefix.size()) : std::string();
        Document* d = find(params["textDocument"]["uri"].text());
        using Handler = Json (Server::*)(Document&, const Json&);
        static const std::unordered_map<std::string, Handler> kHandlers = {
            {"hover", &Server::hover},
            {"definition", &Server::definition},
            {"references", &Server::references},
            {"documentHighlight", &Server::highlights},
            {"prepareRename", &Server::prepare_rename},
            {"rename", &Server::rename},
            {"completion", &Server::completion},
            {"signatureHelp", &Server::signature},
            {"documentSymbol", &Server::symbols},
            {"semanticTokens/full", &Server::tokens},
            {"inlayHint", &Server::hints},
            {"formatting", &Server::formatting},
            {"codeAction", &Server::actions},
        };
        auto h = kHandlers.find(what);
        if (h == kHandlers.end()) throw Refused{kMethodNotFound, "`" + method + "` isn't something this server does"};
        if (!d) return Json();
        return (this->*h->second)(*d, params);
    }

    // --- open files --------------------------------------------------------------------------

    Document* find(const std::string& uri) {
        auto it = open_.find(uri);
        return it == open_.end() ? nullptr : &it->second;
    }

    const Document* open_at(const std::string& key) const {
        for (const auto& [uri, d] : open_) {
            if (d.key == key) return &d;
        }
        return nullptr;
    }

    void open(const Json& item) {
        const std::string& uri = item["uri"].text();
        if (uri.empty()) return;
        Document& d = open_[uri];
        d = Document{};
        d.uri = uri;
        d.path = path_of_uri(uri);
        // A file not saved yet is checked as one in the project's folder, where its imports would be.
        if (d.path.empty()) d.path = whole_path((folders_.empty() ? std::string(".") : folders_[0]) + "/" + unsaved_name(uri));
        d.key = Sources::open_key(d.path);
        d.version = item["version"];
        set_text(d, item["text"].text());
        d.due = Clock::now();
    }

    static std::string unsaved_name(const std::string& uri) {
        std::string name = "unsaved_";
        for (char c : uri) {
            if (std::isalnum(static_cast<unsigned char>(c))) name += static_cast<char>(std::tolower(static_cast<unsigned char>(c)));
        }
        return name + ".calx";
    }

    void set_text(Document& d, const std::string& text) {
        texts_[d.key] = text;
        d.file = std::make_unique<SourceFile>(d.path, text);
        d.checked = false;
    }

    void change(const std::string& uri, const Json& params) {
        Document* d = find(uri);
        if (!d) return;
        d->version = params["textDocument"]["version"];
        for (const Json& c : params["contentChanges"].items()) {
            const Json& r = c["range"];
            if (r.is_null()) {
                set_text(*d, c["text"].text());
                continue;
            }
            std::uint32_t begin = offset(*d, r["start"]), end = std::max(begin, offset(*d, r["end"]));
            std::string text = texts_[d->key];
            text.replace(begin, end - begin, c["text"].text());
            set_text(*d, text);
        }
        d->due = Clock::now() + kPause;
        for (auto& [_, other] : open_) {
            if (&other == d || !uses(other, d->key)) continue;
            other.checked = false;
            if (other.index.size <= kLargeProgram) other.due = Clock::now() + kDependentPause;
        }
    }

    void close(const std::string& uri) {
        Document* d = find(uri);
        if (!d) return;
        std::string key = d->key;
        texts_.erase(key);
        open_.erase(uri);
        // Its errors go with it, and the files that import it read the disk's again.
        notify("textDocument/publishDiagnostics", Json::object({{"uri", uri}, {"diagnostics", Json::array()}}));
        changed_outside(key);
    }

    static bool uses(const Document& d, const std::string& key) {
        return std::find(d.index.files.begin(), d.index.files.end(), key) != d.index.files.end();
    }

    // A file changed on the disk, or in the editor: checks what imports it again. One that came or
    // went can be a module that was missing, so then that's every file.
    void changed_outside(const std::string& key, bool any = false) {
        for (auto& [_, d] : open_) {
            if (d.key != key && (any || uses(d, key))) d.checked = false, d.due = Clock::now() + kPause;
        }
    }

    std::optional<Clock::time_point> next_due() const {
        std::optional<Clock::time_point> first;
        for (const auto& [_, d] : open_) {
            if (d.due && (!first || *d.due < *first)) first = d.due;
        }
        return first;
    }

    void check_due() {
        for (auto& [_, d] : open_) {
            if (!d.due || *d.due > Clock::now()) continue;
            check(d);
            return;  // to see what came in meanwhile first
        }
    }

    IndexRequest request_for(const Document& d) const {
        IndexRequest r;
        r.path = d.path;
        r.text = texts_.at(d.key);
        r.open = &texts_;
        return r;
    }

    // Checks the file, unless it has been since it changed, and gives the editor its errors.
    void check(Document& d) {
        d.due.reset();
        if (d.checked) return;
        try {
            d.index = index_file(request_for(d));
        } catch (const std::exception& e) {
            std::fprintf(stderr, "calx: couldn't check %s: %s\n", d.path.c_str(), e.what());
            d.index = Index{};
        }
        d.checked = true;
        std::vector<Json> all;
        for (const FileProblem& p : d.index.problems) {
            Json one = Json::object({{"range", range(p.range)},
                                     {"severity", p.severity == Severity::error ? 1 : p.severity == Severity::warning ? 2 : 3},
                                     {"source", "calx"},
                                     {"message", p.message}});
            std::vector<Json> related;
            for (const auto& [at, message] : p.notes) {
                if (at.path.empty()) continue;
                related.push_back(Json::object({{"location", location(at)}, {"message", message}}));
            }
            if (!related.empty()) one.set("relatedInformation", Json::array(std::move(related)));
            // Grey rather than a wave, as editors show what could be taken out.
            if (p.message.find("is never used") != std::string::npos || p.message.find("imported but never used") != std::string::npos) {
                one.set("tags", Json::array({1}));
            }
            all.push_back(std::move(one));
        }
        Json params = Json::object({{"uri", d.uri}, {"diagnostics", Json::array(std::move(all))}});
        if (!d.version.is_null()) params.set("version", d.version);
        notify("textDocument/publishDiagnostics", std::move(params));
    }

    std::uint32_t offset(const Document& d, const Json& p) const { return d.file->offset_of(p["line"].index(), p["character"].index()); }

    std::string uri_of(const std::string& path) const {
        const Document* d = open_at(Sources::open_key(path));
        return d ? d->uri : uri_of_path(whole_path(path));
    }

    Json location(const Place& p) const { return Json::object({{"uri", uri_of(p.path)}, {"range", range(p.range)}}); }

    // The name at the cursor of a request, once the file is checked.
    const NameUse* named_at(Document& d, const Json& params) {
        check(d);
        return d.index.at(offset(d, params["position"]));
    }

    // --- what a name is ----------------------------------------------------------------------

    Json hover(Document& d, const Json& params) {
        const NameUse* u = named_at(d, params);
        if (!u) return Json();
        const Named& n = d.index.named[u->named];
        std::string text = "```calx\n" + n.code + "\n```";
        if (!n.where.empty()) text += "\n\n`" + n.where + "`";
        if (!n.doc.empty()) text += "\n\n" + n.doc;
        return Json::object({{"contents", Json::object({{"kind", "markdown"}, {"value", text}})}, {"range", range_of(*d.file, u->begin, u->end)}});
    }

    Json definition(Document& d, const Json& params) {
        const NameUse* u = named_at(d, params);
        if (!u || d.index.named[u->named].at.path.empty()) return Json();
        return location(d.index.named[u->named].at);
    }

    Json highlights(Document& d, const Json& params) {
        std::vector<Json> out;
        if (const NameUse* u = named_at(d, params)) {
            for (const NameUse& o : d.index.uses) {
                if (o.named == u->named) out.push_back(Json::object({{"range", range_of(*d.file, o.begin, o.end)}}));
            }
        }
        return Json::array(std::move(out));
    }

    // Leaves a request that reads many files once the editor has taken it back.
    void stop_if_cancelled() {
        if (inbox_.cancelled(asking_)) throw Refused{kCancelled, "cancelled"};
    }

    // A place one name is written, in any file.
    struct Found {
        std::string path;
        std::string text;  // as it's written, which is another name where an import gave it one
        TextRange range;
        bool declares = false;
        bool shorthand = false;  // as the field in `Point { x }`
        bool paired = false;     // as the local in it
    };

    static void find_uses(const Index& index, std::uint32_t id, const SourceFile& f, std::vector<Found>& out) {
        for (std::size_t i = 0; i < index.uses.size(); i++) {
            const NameUse& u = index.uses[i];
            if (u.named != id) continue;
            auto [l0, c0] = f.editor_position(u.begin);
            auto [l1, c1] = f.editor_position(u.end);
            bool paired = !u.shorthand && ((i + 1 < index.uses.size() && index.uses[i + 1].begin == u.begin && index.uses[i + 1].shorthand) ||
                                           (i > 0 && index.uses[i - 1].begin == u.begin && index.uses[i - 1].shorthand));
            out.push_back({f.path, f.text.substr(u.begin, u.end - u.begin), {{l0, c0}, {l1, c1}}, u.declares, u.shorthand, paired});
        }
    }

    struct Everywhere {
        std::vector<Found> places;
        bool all = true;                      // false if there were too many files to read
        std::string broken;                   // a file with syntax errors, where more could be
        std::map<std::string, Index> closed;  // what each file that isn't open has, by its key
    };

    // Everywhere what `u` names is written. A name other files can use is looked for in each file
    // of the project that has it.
    Everywhere everywhere(Document& d, const NameUse& u) {
        Everywhere out;
        const Named target = d.index.named[u.named];
        if (target.local || target.at.path.empty()) {
            find_uses(d.index, u.named, *d.file, out.places);
            if (syntax_errors(d.path, d.file->text) > 0) out.broken = d.path;
            return out;
        }
        std::string at = Sources::open_key(whole_path(target.at.path));
        std::vector<std::string> files = project_files(d, &out.all);
        for (const std::string& f : {d.path, target.at.path}) files.push_back(whole_path(f));
        for (const auto& [_, o] : open_) files.push_back(whole_path(o.path));  // one not saved yet isn't on the disk
        std::set<std::string> seen;
        std::size_t read = 0;
        for (const std::string& path : files) {
            std::string key = Sources::open_key(path);
            if (!seen.insert(key).second) continue;
            std::string text;
            if (auto o = texts_.find(key); o != texts_.end()) text = o->second;
            else if (!read_file(path, text)) continue;
            if (!has_word(text, target.name)) continue;
            if (++read > kMostSearched) {
                out.all = false;
                break;
            }
            stop_if_cancelled();
            SourceFile f(path, text);
            const Document* o = open_at(key);
            const Index& index = o && o->checked ? o->index : (out.closed[key] = index_file({path, text, &texts_, {}}));
            for (std::uint32_t id = 0; id < index.named.size(); id++) {
                const Named& n = index.named[id];
                if (n.name == target.name && n.at.range == target.at.range && Sources::open_key(whole_path(n.at.path)) == at) {
                    find_uses(index, id, f, out.places);
                }
            }
            bool could = key == at || std::find(index.files.begin(), index.files.end(), at) != index.files.end();
            if (could && syntax_errors(path, text) > 0) out.broken = path;
        }
        return out;
    }

    // The `.calx` files of the project `d` is in: those under the folder its modules start from,
    // and the editor's own folders that hold it. `all` is set to false if there's more than that to
    // look through.
    std::vector<std::string> project_files(const Document& d, bool* all = nullptr) const {
        std::vector<std::string> roots, out;
        if (!d.index.root.empty() || d.checked) roots.push_back(whole_path(d.index.root.empty() ? "." : d.index.root));
        for (const std::string& f : folders_) {
            if (d.key.compare(0, Sources::open_key(f).size(), Sources::open_key(f)) == 0) roots.push_back(whole_path(f));
        }
        std::set<std::string> seen;
        for (const std::string& root : roots) {
            std::error_code ec;
            fs::recursive_directory_iterator it(fs::path(root), fs::directory_options::skip_permission_denied, ec), end;
            for (std::size_t entries = 0; !ec && it != end && entries < kMostFiles; it.increment(ec), entries++) {
                std::string name = it->path().filename().string();
                std::error_code ignored;
                if (it->is_directory(ignored)) {
                    if (name[0] == '.' || name == "build" || name == "node_modules") it.disable_recursion_pending();
                } else if (it->path().extension() == ".calx" && seen.insert(Sources::open_key(it->path().string())).second) {
                    out.push_back(it->path().generic_string());
                }
            }
            if (all && !ec && it != end) *all = false;
        }
        std::sort(out.begin(), out.end());
        return out;
    }

    Json references(Document& d, const Json& params) {
        const NameUse* u = named_at(d, params);
        if (!u) return Json();
        bool declared = params["context"]["includeDeclaration"].truth();
        std::vector<Json> out;
        Everywhere found = everywhere(d, *u);
        for (const Found& f : found.places) {
            if (!f.declares || declared) out.push_back(location({f.path, f.range}));
        }
        if (!found.all) {
            notify("window/showMessage", Json::object({{"type", 3}, {"message", "The project has too many files to search, so some uses can be missing."}}));
        }
        return Json::array(std::move(out));
    }

    // --- renaming ----------------------------------------------------------------------------

    const NameUse& renamed(Document& d, const Json& params) {
        const NameUse* u = named_at(d, params);
        if (!u) throw Refused{kRequestFailed, "There's no name here to change."};
        if (is_alias(d, *u)) return *u;
        const Named& n = d.index.named[u->named];
        if (n.fixed) throw Refused{kRequestFailed, "`" + n.name + "` can't be renamed: " + n.fixed + "."};
        std::string home_error, home = find_home(home_error);
        std::string key = Sources::open_key(whole_path(n.at.path));
        auto in = [](const std::string& file, const std::string& folder) {
            std::string start = Sources::open_key(whole_path(folder)) + "/";
            return file.compare(0, start.size(), start) == 0;
        };
        if (!home.empty() && in(key, home + "/std") && !in(d.key, home + "/std")) {
            throw Refused{kRequestFailed, "`" + n.name + "` can't be renamed: it's part of the standard library."};
        }
        // Each project that uses the package at that commit reads the same files.
        if (in(key, cache_dir())) throw Refused{kRequestFailed, "`" + n.name + "` can't be renamed: it's in a package from git."};
        return *u;
    }

    static std::string written_as(const Document& d, const NameUse& u) { return d.file->text.substr(u.begin, u.end - u.begin); }

    // Whether it's written as `b`, which `import m.{a as b}` or `import a as b` calls it in this file.
    static bool is_alias(const Document& d, const NameUse& u) {
        std::string as = written_as(d, u);
        return is_name(as) && as != d.index.named[u.named].name;
    }

    Json prepare_rename(Document& d, const Json& params) {
        const NameUse& u = renamed(d, params);
        return Json::object({{"range", range_of(*d.file, u.begin, u.end)}, {"placeholder", written_as(d, u)}});
    }

    static std::size_t errors_in(const Index& i) {
        return static_cast<std::size_t>(std::count_if(i.problems.begin(), i.problems.end(), [](const FileProblem& p) { return p.severity == Severity::error; }));
    }

    // Whether each name in `b` means what the one in its place in `a` does.
    static bool same_names(const Index& a, const Index& b) {
        if (a.uses.size() != b.uses.size()) return false;
        std::unordered_map<std::uint32_t, std::uint32_t> there, back;
        for (std::size_t i = 0; i < a.uses.size(); i++) {
            std::uint32_t x = a.uses[i].named, y = b.uses[i].named;
            if (there.emplace(x, y).first->second != y || back.emplace(y, x).first->second != x) return false;
        }
        return true;
    }

    Json rename(Document& d, const Json& params) {
        const std::string& to = params["newName"].text();
        const NameUse u = renamed(d, params);
        const std::string from = written_as(d, u);
        if (!is_name(to)) throw Refused{kRequestFailed, "`" + to + "` isn't a name Calx allows."};
        if (to == from) return Json();
        Everywhere where;
        if (is_alias(d, u)) {
            find_uses(d.index, u.named, *d.file, where.places);
            if (syntax_errors(d.path, d.file->text) > 0) where.broken = d.path;
        } else {
            where = everywhere(d, u);
        }
        std::vector<Found>& places = where.places;
        // Another name for it stays: only what's written as this one changes.
        std::erase_if(places, [&](const Found& f) { return f.text != from; });
        if (!where.all) {
            throw Refused{kRequestFailed, "`" + from + "` can't be renamed: the project has too many files to look for it in."};
        }
        if (!where.broken.empty()) {
            throw Refused{kRequestFailed, "`" + from + "` can't be renamed until the syntax errors in " + file_name(where.broken) + " are fixed."};
        }
        std::vector<std::pair<std::string, std::vector<const Found*>>> files;
        for (const Found& f : places) {
            std::string uri = uri_of(f.path);
            auto it = std::find_if(files.begin(), files.end(), [&](const auto& x) { return x.first == uri; });
            if (it == files.end()) it = files.insert(files.end(), {uri, {}});
            it->second.push_back(&f);
        }
        auto written = [&](const Found& f) { return f.shorthand ? to + ": " + from : f.paired ? from + ": " + to : to; };
        // The files as they'd be are checked first, so that a name that's taken is said here and
        // not left as errors: the same errors as before, and the same places meaning the new name.
        std::unordered_map<std::string, std::string> after = texts_;
        for (const auto& [uri, found] : files) {
            std::string key = Sources::open_key(found[0]->path), text;
            if (auto o = texts_.find(key); o != texts_.end()) text = o->second;
            else if (!read_file(found[0]->path, text)) throw Refused{kRequestFailed, "`" + found[0]->path + "` can't be read."};
            SourceFile f(found[0]->path, text);
            std::vector<std::pair<std::uint32_t, const Found*>> at;
            for (const Found* x : found) at.push_back({f.offset_of(x->range.begin.line, x->range.begin.character), x});
            std::sort(at.begin(), at.end(), [](const auto& a, const auto& b) { return a.first > b.first; });
            for (const auto& [begin, x] : at) text.replace(begin, from.size(), written(*x));
            after[key] = std::move(text);
        }
        for (const auto& [uri, found] : files) {
            stop_if_cancelled();
            const std::string& path = found[0]->path;
            std::string key = Sources::open_key(path);
            auto closed = where.closed.find(key);
            const Index& now = closed != where.closed.end() ? closed->second : open_at(key)->index;
            Index then = index_file({path, after.at(key), &after, {}});
            if (errors_in(then) > errors_in(now) || !same_names(now, then)) {
                throw Refused{kRequestFailed, "`" + to + "` would clash with another name " + (key == d.key ? "here" : "in " + file_name(path)) + "."};
            }
        }
        Json changes = Json::object();
        for (const auto& [uri, found] : files) {
            std::vector<Json> edits;
            for (const Found* f : found) edits.push_back(edit(range(f->range), written(*f)));
            changes.set(uri, Json::array(std::move(edits)));
        }
        return Json::object({{"changes", std::move(changes)}});
    }

    // --- writing code ------------------------------------------------------------------------

    // What could be written at `w`, from the first of the texts it could be in that says.
    Suggestions ask(const Document& d, Word w) {
        IndexRequest r = request_for(d);
        r.marker = kMarker;
        std::vector<std::string> texts = marked_texts(r.text, w, kMarker);
        std::vector<std::pair<std::size_t, std::size_t>> order;  // syntax errors in each, then its place
        for (std::size_t i = 0; i < texts.size(); i++) order.push_back({syntax_errors(d.path, texts[i]), i});
        std::sort(order.begin(), order.end());
        Suggestions s;
        for (std::size_t i = 0; i < order.size() && i < 3; i++) {
            r.text = std::move(texts[order[i].second]);
            s = suggest(r);
            if (s.place != Completion::Place::none) break;
        }
        return s;
    }

    Json completion(Document& d, const Json& params) {
        std::uint32_t at = offset(d, params["position"]);
        const std::string& text = texts_.at(d.key);
        const std::string& typed = params["context"]["triggerCharacter"].text();
        Cursor c = cursor_at(text, at);
        if (!c.code()) return Json();
        Word w = word_at(text, at);
        std::size_t line = text.rfind('\n', w.begin == 0 ? 0 : w.begin - 1);
        line = line == std::string::npos || w.begin == 0 ? 0 : line + 1;
        std::string_view before = std::string_view(text).substr(line, w.begin - line);
        Json where = range_of(*d.file, w.begin, at);
        if (before.compare(0, 7, "import ") == 0) return import_completion(d, std::string(before.substr(7)), where);
        // These are typed all the time, and only an import's line has something to say after one.
        if (typed == " " || typed == "," || typed == "{") return Json();
        // A number, or the name something is being given.
        if (w.begin < at && std::isdigit(static_cast<unsigned char>(text[w.begin]))) return Json();
        std::string_view last = before;
        while (!last.empty() && last.back() == ' ') last.remove_suffix(1);
        std::size_t from = last.size();
        while (from > 0 && std::isalpha(static_cast<unsigned char>(last[from - 1]))) from--;
        std::string_view word = last.size() < before.size() ? last.substr(from) : std::string_view();
        for (const char* k : {"fn", "let", "var", "struct", "enum", "interface", "const", "type", "module"}) {
            if (word == k) return Json();
        }
        Suggestions s = ask(d, w);
        std::vector<Json> out;
        std::set<std::string> names;
        bool opened = w.end < text.size() && text[w.end] == '(';
        for (const Suggestion& x : s.list) {
            if (names.insert(x.name).second) out.push_back(completion_item(x, where, opened));
        }
        if (s.place == Completion::Place::bound) {
            for (const BuiltinName& b : builtin_types()) {
                if (b.name == "Copy" || b.name == "Send") out.push_back(word_item(b.name, 8, b.doc, where, "3"));
            }
        }
        if (s.place == Completion::Place::value || s.place == Completion::Place::type) {
            bool types = s.place == Completion::Place::type;
            for (const BuiltinName& b : builtin_types()) {
                if (names.insert(std::string(b.name)).second) out.push_back(word_item(b.name, 22, b.doc, where, "3"));
            }
            if (!types) {
                for (const BuiltinName& b : builtin_functions()) {
                    if (!names.insert(std::string(b.name)).second) continue;
                    Suggestion x{Candidate::Kind::function, std::string(b.name), "fn " + std::string(b.signature), std::string(b.doc)};
                    x.called = x.builtin = true;
                    x.takes = b.signature.find("()") == std::string_view::npos;
                    out.push_back(completion_item(x, where, opened));
                }
                for (const char* k : {"and", "break", "const", "continue", "else", "fail", "false", "fn", "for", "if", "in", "let", "loop",
                                      "match", "mut", "none", "not", "or", "own", "parallel", "return", "true", "try", "unsafe", "var", "while"}) {
                    out.push_back(word_item(k, 14, {}, where, "4"));
                }
            }
            // `width: 3`, by the names of what the call takes.
            if (!types && !c.open.empty() && c.open.back().kind == '(' && !last.empty() && (last.back() == '(' || last.back() == ',')) {
                if (const Suggestion* call = called_at(d, c.open.back().at)) {
                    for (auto [b, e] : parameters_in(call->detail)) {
                        std::string one = call->detail.substr(b, e - b);
                        std::string name = one.substr(0, one.find(':'));
                        if (is_name(name) && !call->builtin) out.push_back(word_item(name + ": ", 6, "`" + one + "`", where, "1"));
                    }
                }
            }
            if (w.begin < at) offer_imports(d, std::string_view(text).substr(w.begin, at - w.begin), types, where, opened, names, out);
        } else if (s.place == Completion::Place::none && before.find_first_not_of(' ') == std::string_view::npos && c.open.empty()) {
            for (const char* k : {"const", "enum", "extern", "fn", "impl", "import", "interface", "module", "pub", "struct", "type", "unsafe"}) {
                out.push_back(word_item(k, 14, {}, where, "4"));
            }
        }
        return Json::array(std::move(out));
    }

    static Json word_item(std::string_view name, int kind, std::string_view doc, const Json& where, const char* rank) {
        Json one = Json::object({{"label", name}, {"kind", kind}, {"sortText", rank + std::string(name)}, {"textEdit", edit(where, std::string(name))}});
        if (!doc.empty()) one.set("documentation", Json::object({{"kind", "markdown"}, {"value", doc}}));
        return one;
    }

    Json completion_item(const Suggestion& x, const Json& where, bool opened) const {
        std::string put = x.name;
        bool snippet = false;
        if (x.called && !opened) {
            if (!x.takes) put += "()";
            else if (snippets_) put += "($0)", snippet = true;
        }
        using K = Candidate::Kind;
        const char* rank = x.kind == K::local || x.kind == K::parameter || x.kind == K::field || x.kind == K::variant ? "0"
                           : x.builtin                                                                               ? "2"
                                                                                                                      : "1";
        Json one = Json::object({{"label", x.name}, {"kind", completion_kind(x.kind)}, {"sortText", rank + x.name}, {"textEdit", edit(where, put)}});
        if (!x.detail.empty()) one.set("detail", x.detail);
        if (!x.doc.empty()) one.set("documentation", Json::object({{"kind", "markdown"}, {"value", x.doc}}));
        if (snippet) one.set("insertTextFormat", 2);
        return one;
    }

    // `import std.` and `import std.fs.{`: the modules there, or the names in one.
    Json import_completion(const Document& d, const std::string& path, const Json& where) {
        std::vector<Json> out;
        std::size_t brace = path.find('{');
        if (brace != std::string::npos) {
            std::string module = path.substr(0, brace);
            while (!module.empty() && (module.back() == '.' || module.back() == ' ')) module.pop_back();
            for (const Suggestion& x : module_names(request_for(d), module)) {
                if (!has_word(path.substr(brace), x.name)) out.push_back(completion_item(x, where, true));
            }
            return Json::array(std::move(out));
        }
        std::size_t dot = path.rfind('.');
        std::string folder = dot == std::string::npos ? std::string() : path.substr(0, dot);
        std::replace(folder.begin(), folder.end(), '.', '/');
        std::string home_error, home = find_home(home_error);
        bool in_std = folder == "std" || folder.compare(0, 4, "std/") == 0;
        std::string base = in_std ? home : d.index.root.empty() ? fs::path(d.path).parent_path().string() : d.index.root;
        if (folder.empty() && !home.empty()) out.push_back(word_item("std", 9, "The standard library.", where, "0"));
        std::error_code ec;
        std::set<std::string> names;
        for (fs::directory_iterator it(fs::path(base) / folder, ec), end; !ec && it != end; it.increment(ec)) {
            std::string name = it->path().stem().string();
            std::error_code ignored;
            bool module = it->path().extension() == ".calx" || (it->is_directory(ignored) && holds_modules(it->path()));
            if (module && is_name(name) && Sources::open_key(it->path().string()) != d.key) names.insert(name);
        }
        for (const std::string& n : names) out.push_back(word_item(n, 9, {}, where, "1"));
        // After a module's `.` its names can come one at a time, in braces.
        if (!folder.empty()) out.push_back(word_item("{}", 14, "The names to import.", where, "2"));
        return Json::array(std::move(out));
    }

    static bool holds_modules(const fs::path& folder) {
        std::error_code ec;
        for (fs::directory_iterator it(folder, ec), end; !ec && it != end; it.increment(ec)) {
            if (it->path().extension() == ".calx") return true;
        }
        return false;
    }

    // --- names from modules the file doesn't import yet --------------------------------------

    struct Importable {
        std::string module, name, kind;
    };

    // The `pub` names of the standard library's modules and the project's, read from their text.
    std::vector<Importable> importable(const Document& d) {
        std::vector<Importable> out;
        std::string home_error, home = find_home(home_error);
        auto add = [&](const std::string& path, const std::string& root, const std::string& prefix) {
            std::error_code ec;
            fs::file_time_type changed = fs::last_write_time(fs::path(path), ec);
            std::string key = Sources::open_key(path);
            if (ec || key == d.key) return;
            Outside& o = outside_[key];
            if (o.changed != changed || o.names.empty()) {
                o.changed = changed;
                o.names.clear();
                std::string text;
                if (read_file(path, text)) {
                    for (Declared& x : declared_in(text)) {
                        if (x.is_pub) o.names.push_back({std::move(x.name), std::string(x.kind)});
                    }
                }
            }
            std::string module = fs::path(path).lexically_relative(fs::path(root)).replace_extension().generic_string();
            std::replace(module.begin(), module.end(), '/', '.');
            for (const auto& [name, kind] : o.names) out.push_back({prefix + module, name, kind});
        };
        if (!home.empty()) {
            if (std_files_.empty()) {
                std::error_code ec;
                for (fs::recursive_directory_iterator it(fs::path(home) / "std", ec), end; !ec && it != end; it.increment(ec)) {
                    if (it->path().extension() == ".calx") std_files_.push_back(it->path().generic_string());
                }
            }
            for (const std::string& f : std_files_) add(f, home + "/std", "std.");
        }
        std::string root = whole_path(d.index.root.empty() ? fs::path(d.path).parent_path().string() : d.index.root);
        for (const std::string& f : project_files(d)) {
            std::string name = fs::path(f).lexically_relative(fs::path(root)).generic_string();
            if (name.compare(0, 2, "..") != 0) add(f, root, {});
        }
        return out;
    }

    // The edit that imports `name` from `module`: into the braces that import from it already, or
    // on a line after the last import.
    static Json import_edit(const SourceFile& f, const std::string& text, const std::string& module, const std::string& name) {
        std::uint32_t after = 0;
        bool imports = false;
        std::size_t start_at = 0;
        // A script's `#!` line stays the first.
        if (text.compare(0, 2, "#!") == 0) start_at = after = static_cast<std::uint32_t>(std::min(text.find('\n'), text.size() - 1) + 1);
        for (std::size_t i = start_at; i < text.size();) {
            std::size_t stop = text.find('\n', i);
            if (stop == std::string::npos) stop = text.size();
            std::string_view line = std::string_view(text).substr(i, stop - i);
            std::string start = "import " + module + ".{";
            if (line.compare(0, start.size(), start) == 0) {
                std::size_t close = text.find('}', i);
                if (close != std::string::npos) {
                    std::size_t end = close;
                    while (end > i && (std::isspace(static_cast<unsigned char>(text[end - 1])) || text[end - 1] == ',')) end--;
                    auto at = static_cast<std::uint32_t>(end);
                    return edit(range_of(f, at, at), (text[end - 1] == '{' ? "" : ", ") + name);
                }
            }
            if (line.compare(0, 7, "import ") == 0) {
                // One over several lines ends at its brace.
                if (line.find('{') != std::string_view::npos && line.find('}') == std::string_view::npos) {
                    std::size_t close = text.find('}', stop);
                    if (close != std::string::npos) stop = std::min(text.size(), text.find('\n', close));
                }
                imports = true;
                after = static_cast<std::uint32_t>(std::min(stop + 1, text.size()));
            } else if (!imports && (line.compare(0, 7, "module ") == 0 || (line.compare(0, 2, "//") == 0 && line.compare(0, 3, "///") != 0))) {
                // `///` lines stay with what's after them.
                after = static_cast<std::uint32_t>(std::min(stop + 1, text.size()));
            } else if (!line.empty() && line != "\r" && line.compare(0, 2, "//") != 0) {
                break;
            }
            i = stop + 1;
        }
        std::string put = "import " + module + ".{" + name + "}\n";
        if (after == text.size() && !text.empty() && text.back() != '\n') put = "\n" + put;
        if (!imports) put = (after ? "\n" : "") + put + (after < text.size() && text[after] != '\n' && text[after] != '\r' ? "\n" : "");
        return edit(range_of(f, after, after), put);
    }

    void offer_imports(const Document& d, std::string_view start, bool types, const Json& where, bool opened, std::set<std::string>& names,
                       std::vector<Json>& out) {
        if (start.size() < 2) return;
        auto same = [](char a, char b) { return std::tolower(static_cast<unsigned char>(a)) == std::tolower(static_cast<unsigned char>(b)); };
        std::size_t found = 0;
        for (const Importable& x : importable(d)) {
            bool type = x.kind != "fn" && x.kind != "const";
            if ((types && !type) || x.name.size() < start.size() || names.count(x.name)) continue;
            if (!std::equal(start.begin(), start.end(), x.name.begin(), same)) continue;
            if (++found > 100) return;
            using K = Candidate::Kind;
            Suggestion s{x.kind == "fn"          ? K::function
                         : x.kind == "struct"    ? K::struct_
                         : x.kind == "enum"      ? K::enum_
                         : x.kind == "interface" ? K::interface
                         : x.kind == "const"     ? K::constant
                                                 : K::alias,
                         x.name, "import from " + x.module, {}};
            s.called = x.kind == "fn";
            s.takes = true;
            Json one = completion_item(s, where, opened);
            // After every name the file has already.
            Json ranked = Json::object({{"additionalTextEdits", Json::array({import_edit(*d.file, texts_.at(d.key), x.module, x.name)})},
                                        {"labelDetails", Json::object({{"description", x.module}})}});
            for (const char* k : {"label", "kind", "textEdit", "detail", "insertTextFormat"}) {
                if (!one[k].is_null()) ranked.set(k, one[k]);
            }
            ranked.set("sortText", "5" + x.name);
            out.push_back(std::move(ranked));
        }
    }

    // --- the call being written --------------------------------------------------------------

    // The function called by the brackets that open at `at`, or null.
    const Suggestion* called_at(const Document& d, std::uint32_t at) {
        const std::string& text = texts_.at(d.key);
        Word w = word_at(text, at);
        std::string name = text.substr(w.begin, w.end - w.begin);
        if (w.begin == w.end || w.end != at || is_keyword(name)) return nullptr;
        std::string before = text.substr(0, at);
        std::string_view line = std::string_view(before).substr(before.rfind('\n') + 1);
        if (line.find("fn " + name) != std::string_view::npos) return nullptr;  // its declaration
        if (asked_.uri != d.uri || asked_.before != before) {
            asked_ = {d.uri, before, {}};
            for (Suggestion& x : ask(d, w).list) {
                if (x.name == name && x.called) asked_.found.push_back(std::move(x));
            }
            for (const BuiltinName& b : builtin_functions()) {
                if (b.name != name || !asked_.found.empty()) continue;
                asked_.found.push_back({Candidate::Kind::function, name, "fn " + std::string(b.signature), std::string(b.doc), true, true});
            }
        }
        return asked_.found.empty() ? nullptr : &asked_.found[0];
    }

    Json signature(Document& d, const Json& params) {
        std::uint32_t at = offset(d, params["position"]);
        Cursor c = cursor_at(texts_.at(d.key), at);
        if (c.comment) return Json();
        const OpenBracket* call = nullptr;
        for (std::size_t k = c.open.size(); k-- > 0 && !call;) {
            // A closure's body, or a block, is no longer in the call's arguments.
            if (c.open[k].kind == '{' || c.open[k].kind == '$') return Json();
            if (c.open[k].kind == '(') call = &c.open[k];
        }
        const Suggestion* found = call ? called_at(d, call->at) : nullptr;
        if (!found) return Json();
        const Suggestion& x = *found;
        std::vector<Json> parts;
        for (auto [from, to] : parameters_in(x.detail)) parts.push_back(Json::object({{"label", x.detail.substr(from, to - from)}}));
        std::uint32_t active = call->commas;
        Json one = Json::object({{"label", x.detail}, {"parameters", Json::array(std::move(parts))}});
        if (!x.doc.empty()) one.set("documentation", Json::object({{"kind", "markdown"}, {"value", x.doc}}));
        return Json::object({{"signatures", Json::array({std::move(one)})}, {"activeSignature", 0}, {"activeParameter", active}});
    }

    // --- the whole file ----------------------------------------------------------------------

    static Json symbol(const SourceFile& f, const OutlineItem& o) {
        std::vector<Json> inside;
        for (const OutlineItem& x : o.inside) inside.push_back(symbol(f, x));
        // An editor refuses a name outside its item.
        std::uint32_t begin = std::max(o.name_span.begin, o.span.begin), end = std::min(std::max(o.name_span.end, begin), o.span.end);
        Json one = Json::object({{"name", o.name}, {"kind", symbol_kind(o.kind)}, {"range", range_of(f, o.span.begin, o.span.end)},
                                 {"selectionRange", range_of(f, std::min(begin, end), end)}});
        if (!o.detail.empty()) one.set("detail", o.detail);
        if (!inside.empty()) one.set("children", Json::array(std::move(inside)));
        return one;
    }

    Json symbols(Document& d, const Json&) {
        check(d);
        std::vector<Json> out;
        for (const OutlineItem& o : d.index.outline) out.push_back(symbol(*d.file, o));
        return Json::array(std::move(out));
    }

    Json workspace_symbols(const std::string& query) {
        std::vector<Json> out;
        std::set<std::string> seen;
        Document nowhere;
        std::vector<std::string> files;
        for (const std::string& folder : folders_) {
            nowhere.index.root = folder;
            nowhere.key = Sources::open_key(folder);
            for (std::string& f : project_files(nowhere)) files.push_back(std::move(f));
        }
        auto lower = [](char c) { return std::tolower(static_cast<unsigned char>(c)); };
        // Its letters in order, as editors match what's typed.
        auto matches = [&](const std::string& name) {
            std::size_t at = 0;
            for (char c : name) {
                if (at < query.size() && lower(c) == lower(query[at])) at++;
            }
            return at == query.size();
        };
        for (const std::string& path : files) {
            std::string key = Sources::open_key(path), text;
            if (!seen.insert(key).second) continue;
            if (auto o = texts_.find(key); o != texts_.end()) text = o->second;
            else if (!read_file(path, text)) continue;
            std::unique_ptr<SourceFile> f;
            for (const Declared& x : declared_in(text)) {
                if (!matches(x.name)) continue;
                if (!f) f = std::make_unique<SourceFile>(path, text);
                int kind = x.kind == "fn" ? 12 : x.kind == "struct" ? 23 : x.kind == "enum" ? 10 : x.kind == "interface" ? 11 : x.kind == "const" ? 14 : 5;
                auto end = x.at + static_cast<std::uint32_t>(x.name.size());
                out.push_back(Json::object({{"name", x.name}, {"kind", kind},
                                            {"location", Json::object({{"uri", uri_of(path)}, {"range", range_of(*f, x.at, end)}})}}));
                if (out.size() >= 500) return Json::array(std::move(out));
            }
        }
        return Json::array(std::move(out));
    }

    Json tokens(Document& d, const Json&) {
        check(d);
        std::vector<Json> data;
        TextPosition last;
        std::uint32_t past = 0;
        for (const NameUse& u : d.index.uses) {
            if (u.shorthand || u.begin < past) continue;
            const Named& n = d.index.named[u.named];
            if (n.name == "self") continue;  // a keyword, which the grammar colours
            auto [line, character] = d.file->editor_position(u.begin);
            auto [_, end] = d.file->editor_position(u.end);
            bool fixed = n.kind == NamedKind::constant || (n.kind == NamedKind::variable && n.code.compare(0, 4, "let ") == 0);
            bool builtin = n.at.path.empty() && n.kind != NamedKind::module;
            data.push_back(line - last.line);
            data.push_back(line == last.line ? character - last.character : character);
            data.push_back(end - character);
            data.push_back(token_type(n.kind));
            data.push_back((u.declares ? 1 : 0) | (fixed ? 2 : 0) | (builtin ? 4 : 0));
            last = {line, character};
            past = u.end;
        }
        return Json::object({{"data", Json::array(std::move(data))}});
    }

    Json hints(Document& d, const Json& params) {
        check(d);
        std::uint32_t from = offset(d, params["range"]["start"]), to = offset(d, params["range"]["end"]);
        std::vector<Json> out;
        for (const TypeHint& h : d.index.hints) {
            if (h.at < from || h.at > to) continue;
            auto [line, character] = d.file->editor_position(h.at);
            std::string type = h.type.size() > 40 ? h.type.substr(0, 37) + "..." : h.type;
            out.push_back(Json::object({{"position", position({line, character})}, {"label", ": " + type}, {"kind", 1}}));
        }
        return Json::array(std::move(out));
    }

    Json formatting(Document& d, const Json&) {
        const std::string& text = texts_.at(d.key);
        std::string to, error;
        // A file that doesn't parse stays as it is, and its errors are shown already.
        if (!format_source(d.path, text, to, error) || to == text) return Json::array();
        // Only the lines that change, so the cursor and what's folded stay where they were.
        std::size_t begin = 0, end = text.size(), end_to = to.size();
        while (begin < end && begin < end_to && text[begin] == to[begin]) begin++;
        while (begin > 0 && text[begin - 1] != '\n') begin--;
        while (end > begin && end_to > begin && text[end - 1] == to[end_to - 1]) end--, end_to--;
        while (end < text.size() && end > 0 && text[end - 1] != '\n') end++, end_to++;
        return Json::array({edit(range_of(*d.file, static_cast<std::uint32_t>(begin), static_cast<std::uint32_t>(end)),
                                 to.substr(begin, end_to - begin))});
    }

    // --- fixes -------------------------------------------------------------------------------

    Json actions(Document& d, const Json& params) {
        check(d);
        std::uint32_t from = offset(d, params["range"]["start"]), to = offset(d, params["range"]["end"]);
        const std::string& text = texts_.at(d.key);
        std::vector<Json> out;
        std::vector<Importable> names;
        for (const FileProblem& p : d.index.problems) {
            std::uint32_t begin = d.file->offset_of(p.range.begin.line, p.range.begin.character);
            std::uint32_t end = d.file->offset_of(p.range.end.line, p.range.end.character);
            if (end < from || begin > to) continue;
            auto offer_all = [&](std::string title, std::vector<Json> edits) {
                Json changes = Json::object();
                changes.set(d.uri, Json::array(std::move(edits)));
                Json problem = Json::object({{"range", range(p.range)}, {"severity", 1}, {"source", "calx"}, {"message", p.message}});
                out.push_back(Json::object({{"title", std::move(title)}, {"kind", "quickfix"}, {"diagnostics", Json::array({std::move(problem)})},
                                            {"edit", Json::object({{"changes", std::move(changes)}})}}));
            };
            auto offer = [&](std::string title, Json change) { offer_all(std::move(title), {std::move(change)}); };
            auto says = [&](std::string_view s) { return p.message.find(s) != std::string::npos; };
            std::size_t q0 = p.message.find('`'), q1 = q0 == std::string::npos ? q0 : p.message.find('`', q0 + 1);
            std::string name = q1 == std::string::npos ? std::string() : p.message.substr(q0 + 1, q1 - q0 - 1);
            std::uint32_t at = begin;
            // Where its name is, in a span that can hold more.
            if (std::size_t in = text.find(name, begin); !name.empty() && in != std::string::npos && in < end) at = static_cast<std::uint32_t>(in);
            auto name_end = at + static_cast<std::uint32_t>(name.size());
            if (says("declare it with `let`")) {
                std::size_t var = text.rfind("var ", at);
                if (var != std::string::npos && text.find('\n', var) > at) {
                    auto v = static_cast<std::uint32_t>(var);
                    offer("Declare `" + name + "` with `let`", edit(range_of(*d.file, v, v + 3), "let"));
                }
            } else if (says("take it without `mut`") || says("go over them without `mut`")) {
                std::size_t mut = says("take it") ? parameter_mut(text, at, name_end) : loop_mut(text, name_end);
                if (mut != std::string::npos) {
                    auto m = static_cast<std::uint32_t>(mut);
                    offer("Take out `mut`", edit(range_of(*d.file, m, m + 4), ""));
                }
            } else if (says("imported but never used")) {
                offer("Take out the import of `" + name + "`", drop_import(*d.file, text, at, name_end));
            } else if (says("is never used") && is_name(name) && !says("function `") && text.compare(at, name.size(), name) == 0) {
                const NameUse* u = d.index.at(at);
                if (u && u->begin == at &&
                    (d.index.named[u->named].kind == NamedKind::variable || d.index.named[u->named].kind == NamedKind::parameter)) {
                    // Never read, it can still be assigned, or be a field's name too in `Point { x }`.
                    std::vector<Found> found;
                    find_uses(d.index, u->named, *d.file, found);
                    std::vector<Json> edits;
                    for (const Found& f : found) edits.push_back(edit(range(f.range), (f.paired ? name + ": _" : "_") + name));
                    offer_all("Name it `_" + name + "`", std::move(edits));
                }
            } else if (p.message.compare(0, 8, "unknown ") == 0 && is_name(name)) {
                bool type = says("unknown type");
                if (names.empty()) names = importable(d);
                int offered = 0;
                for (const Importable& x : names) {
                    if (x.name != name || (type && (x.kind == "fn" || x.kind == "const")) || ++offered > 8) continue;
                    offer("Import `" + name + "` from " + x.module, import_edit(*d.file, text, x.module, name));
                }
            }
        }
        return Json::array(std::move(out));
    }

    static std::size_t skip_spaces(const std::string& text, std::size_t i) {
        while (i < text.size() && std::isspace(static_cast<unsigned char>(text[i]))) i++;
        return i;
    }

    // Where the `mut ` of a parameter is, whose name is from `begin` to `end`: in `mut self` or
    // `name: mut T`.
    static std::size_t parameter_mut(const std::string& text, std::size_t begin, std::size_t end) {
        if (begin >= 4 && text.compare(begin - 4, 8, "mut self") == 0) return begin - 4;
        std::size_t i = skip_spaces(text, end);
        if (i >= text.size() || text[i] != ':') return std::string::npos;
        i = skip_spaces(text, i + 1);
        return text.compare(i, 4, "mut ") == 0 ? i : std::string::npos;
    }

    // Where the `mut ` of `for x in mut xs` is, whose variable's name ends at `end`.
    static std::size_t loop_mut(const std::string& text, std::size_t end) {
        std::size_t i = text.find(" in ", end);
        if (i == std::string::npos || i > text.find('\n', end)) return std::string::npos;
        i = skip_spaces(text, i + 4);
        return text.compare(i, 4, "mut ") == 0 ? i : std::string::npos;
    }

    // Takes a name out of its import's braces, or the whole line when it's the only one.
    static Json drop_import(const SourceFile& f, const std::string& text, std::uint32_t begin, std::uint32_t end) {
        std::size_t line = text.rfind("import ", begin), open = text.rfind('{', begin), close = text.find('}', end);
        bool braces = line != std::string::npos && open != std::string::npos && open > line && close != std::string::npos;
        std::string_view all = std::string_view(text);
        if (braces && all.substr(open, close - open).find(',') != std::string_view::npos) {
            std::size_t from = begin, to = end;
            // `name as other`, whichever of the two the error is at.
            while (to < close && text[to] != ',') to++;
            while (from > open + 1 && text[from - 1] != ',' ) from--;
            if (text[to] == ',') {
                to++;
                while (to < close && std::isspace(static_cast<unsigned char>(text[to]))) to++;
                while (from < begin && std::isspace(static_cast<unsigned char>(text[from]))) from++;
            } else {
                from--;  // the last one takes the comma before it
            }
            return edit(range_of(f, static_cast<std::uint32_t>(from), static_cast<std::uint32_t>(to)), "");
        }
        std::size_t stop = text.find('\n', braces ? close : end);
        stop = stop == std::string::npos ? text.size() : stop + 1;
        if (line == std::string::npos) line = begin;
        return edit(range_of(f, static_cast<std::uint32_t>(line), static_cast<std::uint32_t>(stop)), "");
    }

    std::FILE* out_;
    Inbox inbox_;
    bool initialized_ = false, shut_down_ = false;
    bool snippets_ = false, watches_ = false;
    std::vector<std::string> folders_;
    std::unordered_map<std::string, Document> open_;      // by URI
    std::unordered_map<std::string, std::string> texts_;  // the text of each, by its `open_key`
    std::unordered_map<std::string, Outside> outside_;
    std::vector<std::string> std_files_;
    SignatureAsked asked_;
    Json asking_;  // the request being answered, by its id
};

}  // namespace

int run_lsp(const std::vector<std::string>& args) {
    for (const std::string& a : args) {
        // Editors say which way they'll talk, and this is the only one.
        if (a == "--stdio") continue;
        std::fprintf(stderr, "calx: lsp takes no arguments; an editor runs it, and talks to it over standard input and output\n");
        return 2;
    }
    // Checking a file can run its attributes' programs, and anything that prints to standard output
    // would break into the messages there. So they go out by a copy of it, and it goes to standard
    // error from here on.
    std::fflush(stdout);
#ifdef _WIN32
    int copy = _dup(1);
    _dup2(2, 1);
    _setmode(copy, _O_BINARY);
    _setmode(0, _O_BINARY);
    std::FILE* out = _fdopen(copy, "wb");
#else
    int copy = dup(1);
    dup2(2, 1);
    std::FILE* out = fdopen(copy, "wb");
#endif
    if (!out) return 1;
    // It runs beside everything else on the machine, all day, so it leaves most of it alone.
#ifdef _WIN32
    if (!std::getenv("CALX_CHECK_THREADS")) _putenv_s("CALX_CHECK_THREADS", "4");
#else
    setenv("CALX_CHECK_THREADS", "4", 0);
#endif
    int status = Server(stdin, out).run();
    std::fflush(out);
    // The thread that reads messages is still waiting for one.
    std::_Exit(status);
}

}  // namespace calx
