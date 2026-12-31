#include "incr.h"
#include "jobs.h"

#include <algorithm>
#include <atomic>
#include <chrono>
#include <cstring>
#include <filesystem>
#include <functional>
#include <memory>
#include <thread>

#include "contracts.h"
#include "modules.h"

namespace fs = std::filesystem;

namespace calx {

namespace {

constexpr char kMagic[8] = {'C', 'L', 'X', 'I', 'N', 'C', '0', '1'};
constexpr std::uint32_t kIncrVersion = 6;

std::string dir_listing_hash(const std::string& dir) {
    std::error_code ec;
    std::vector<std::string> entries;
    for (const auto& e : fs::directory_iterator(dir, ec)) {
        std::string nm = e.path().filename().string();
        if (e.is_directory(ec)) {
            entries.push_back("d:" + nm);
        } else if (nm == "calx.toml" || (nm.size() > 5 && nm.compare(nm.size() - 5, 5, ".calx") == 0)) {
            entries.push_back("f:" + nm);
        }
    }
    if (ec) return {};
    std::sort(entries.begin(), entries.end());
    std::vector<std::string_view> views;
    views.reserve(entries.size() + 1);
    views.emplace_back("dir-v1");
    for (const std::string& s : entries) views.emplace_back(s);
    return hash_hex(views);
}

#ifdef _WIN32
constexpr std::int64_t kRacy = 20'000'000;
#else
constexpr std::int64_t kRacy = 2'000'000'000;
#endif

// Compact binary writer / reader for manifests.
struct Writer {
    std::string buf;

    void u8(std::uint8_t v) { buf.push_back(static_cast<char>(v)); }
    void u32(std::uint32_t v) {
        char b[4];
        std::memcpy(b, &v, 4);
        buf.append(b, 4);
    }
    void u64(std::uint64_t v) {
        char b[8];
        std::memcpy(b, &v, 8);
        buf.append(b, 8);
    }
    void i64(std::int64_t v) { u64(static_cast<std::uint64_t>(v)); }
    void str(std::string_view s) {
        u32(static_cast<std::uint32_t>(s.size()));
        buf.append(s.data(), s.size());
    }
    void stamp(const Stamp& s) {
        u64(s.size);
        i64(s.time);
        u8(s.ok ? 1 : 0);
    }
    void unit(const IncrUnit& u) {
        str(u.name);
        str(u.obj_path);
        str(u.content_hash);
        u64(u.rt_mask);
    }
    void str_vec(const std::vector<std::string>& xs) {
        u32(static_cast<std::uint32_t>(xs.size()));
        for (const std::string& x : xs) str(x);
    }
};

struct Reader {
    std::string_view data;
    std::size_t pos = 0;
    bool ok = true;

    bool need(std::size_t n) {
        if (!ok || pos + n > data.size()) {
            ok = false;
            return false;
        }
        return true;
    }
    std::uint8_t u8() {
        if (!need(1)) return 0;
        return static_cast<std::uint8_t>(data[pos++]);
    }
    std::uint32_t u32() {
        if (!need(4)) return 0;
        std::uint32_t v;
        std::memcpy(&v, data.data() + pos, 4);
        pos += 4;
        return v;
    }
    std::uint64_t u64() {
        if (!need(8)) return 0;
        std::uint64_t v;
        std::memcpy(&v, data.data() + pos, 8);
        pos += 8;
        return v;
    }
    std::int64_t i64() { return static_cast<std::int64_t>(u64()); }
    std::string str() {
        std::uint32_t n = u32();
        if (!need(n)) return {};
        std::string s(data.data() + pos, n);
        pos += n;
        return s;
    }
    Stamp stamp() {
        Stamp s;
        s.size = u64();
        s.time = i64();
        s.ok = u8() != 0;
        return s;
    }
    IncrUnit unit() {
        IncrUnit u;
        u.name = str();
        u.obj_path = str();
        u.content_hash = str();
        u.rt_mask = u64();
        return u;
    }
    std::vector<std::string> str_vec() {
        std::uint32_t n = u32();
        if (!ok || n > 10'000'000) {
            ok = false;
            return {};
        }
        std::vector<std::string> xs;
        xs.reserve(n);
        for (std::uint32_t i = 0; i < n && ok; i++) xs.push_back(str());
        return xs;
    }
};

std::string dotted(const Slice<Name>& parts, const Names& names) {
    std::string out;
    for (std::size_t i = 0; i < parts.size(); i++) {
        if (i) out += '.';
        out += names.text(parts[i]);
    }
    return out;
}

bool is_builtin_attr(std::string_view n) {
    return n == "test" || n == "export" || n == "export_c" || n == "on_load" || n == "track_caller" ||
           n == "handle" || n == "link" || n == "link_name" || n == "attribute" || n == "packed" || n == "align" ||
           n == "repr" || n == "inline" || n == "noinline" || n == "cold" || limits_function(n);
}

// Appends `seg` to `out`, stripping `//` comments (but `///` ones only without `keep_docs`) and
// empty/whitespace-only lines while leaving strings, raw strings, and char literals untouched.
void append_stripped_code(std::string& out, std::string_view seg, bool keep_docs = false) {
    std::size_t n = seg.size();
    std::size_t i = 0;
    std::string line;
    line.reserve(256);
    // A raw string goes straight to `out`, so the line it ends on isn't blank even when `line` is
    // empty after it, and still needs its newline, or the next item joins it (CLX-775).
    bool after_raw = false;
    auto flush_line = [&] {
        std::size_t a = 0;
        while (a < line.size() && (line[a] == ' ' || line[a] == '\t' || line[a] == '\r')) a++;
        if (a < line.size()) {
            // Trim trailing spaces / \r.
            std::size_t b = line.size();
            while (b > a && (line[b - 1] == ' ' || line[b - 1] == '\t' || line[b - 1] == '\r')) b--;
            out.append(line.data(), b);
            out.push_back('\n');
        } else if (after_raw) {
            out.push_back('\n');
        }
        line.clear();
        after_raw = false;
    };
    while (i < n) {
        char c = seg[i];
        if (c == '\n') {
            flush_line();
            i++;
            continue;
        }
        if (c == '/' && i + 1 < n && seg[i + 1] == '/') {
            std::size_t start = i;
            while (i < n && seg[i] != '\n') i++;
            if (keep_docs && start + 2 < i && seg[start + 2] == '/') line.append(seg.data() + start, i - start);
            continue;
        }
        if (c == '"') {
            std::size_t start = i++;
            int interp = 0;
            while (i < n) {
                char sc = seg[i];
                if (sc == '\\' && i + 1 < n) {
                    i += 2;
                    continue;
                }
                if (sc == '{') {
                    interp++;
                    i++;
                    continue;
                }
                if (sc == '}' && interp > 0) {
                    interp--;
                    i++;
                    continue;
                }
                if (sc == '"' && interp == 0) {
                    i++;
                    break;
                }
                if (sc == '\n' && interp == 0) break;
                i++;
            }
            line.append(seg.data() + start, i - start);
            continue;
        }
        if (c == '\'') {
            std::size_t start = i++;
            if (i < n && seg[i] == '\\') i += (i + 1 < n) ? 2 : 1;
            while (i < n && seg[i] != '\'' && seg[i] != '\n') i++;
            if (i < n && seg[i] == '\'') i++;
            line.append(seg.data() + start, i - start);
            continue;
        }
        if (c == '#') {
            std::size_t p = i, hashes = 0;
            while (p < n && seg[p] == '#') {
                p++;
                hashes++;
            }
            if (p < n && seg[p] == '"') {
                // Keep raw strings verbatim (may span multiple lines).
                std::size_t start = i;
                i = p + 1;
                while (i < n) {
                    if (seg[i] == '"') {
                        std::size_t h = 0;
                        while (h < hashes && i + 1 + h < n && seg[i + 1 + h] == '#') h++;
                        bool after = i + 1 + hashes < n && seg[i + 1 + hashes] == '{';
                        if (h == hashes && !after) {
                            i += 1 + hashes;
                            break;
                        }
                    }
                    i++;
                }
                // Flush any pending line prefix + raw string directly so indentation stays exact.
                out.append(line);
                line.clear();
                out.append(seg.data() + start, i - start);
                after_raw = true;
                continue;
            }
        }
        line.push_back(c);
        i++;
    }
    flush_line();
}

// Replaces all skipped body spans inside `[slice_begin, slice_end)` with `{}` and returns the
// normalized text for hashing.
std::string slice_without_bodies(std::string_view src, std::uint32_t slice_begin, std::uint32_t slice_end,
                                 const std::vector<SkippedBody>& skipped) {
    if (slice_begin >= slice_end || slice_end > src.size()) return {};
    std::string out;
    auto it = std::lower_bound(skipped.begin(), skipped.end(), slice_begin,
                               [](const SkippedBody& b, std::uint32_t pos) { return b.end <= pos; });
    std::uint32_t cur = slice_begin;
    while (it != skipped.end() && it->begin < slice_end) {
        if (it->begin >= cur && it->end <= slice_end) {
            append_stripped_code(out, src.substr(cur, it->begin - cur));
            if (!out.empty() && out.back() == '\n') out.pop_back();
            out += " {}\n";
            cur = it->end;
        }
        ++it;
    }
    if (cur < slice_end) append_stripped_code(out, src.substr(cur, slice_end - cur));
    return out;
}

// Collects all identifier `Name`s referenced anywhere inside an item's declaration (or body,
// for generic functions / const initializers / defaults) so `pub_interface_hash` includes
// every private type/const/helper reachable from public items.
struct RefCollector {
    std::unordered_set<Name>& out;

    void walk_path(const Path& p) {
        for (Name n : p.parts) if (n) out.insert(n);
    }
    void walk_type(const TypeExpr* t) {
        if (!t) return;
        walk_path(t->path);
        for (const TypeExpr* a : t->args) walk_type(a);
        walk_type(t->inner);
        walk_type(t->error);
        walk_expr(t->length);
    }
    void walk_pat(const Pattern* p) {
        if (!p) return;
        walk_path(p->path);
        for (const Pattern* e : p->elems) walk_pat(e);
        for (const FieldPattern& fp : p->fields) walk_pat(fp.pattern);
        walk_expr(p->value);
        walk_expr(p->end);
    }
    void walk_block(const Block* b) {
        if (!b) return;
        for (const Stmt* s : b->stmts) {
            walk_pat(s->pattern);
            walk_type(s->type);
            walk_expr(s->value);
            walk_expr(s->target);
            walk_expr(s->else_);
            walk_block(s->else_block);
            walk_expr(s->cond);
            walk_block(s->body);
            walk_expr(s->pool);
        }
        walk_expr(b->tail);
    }
    void walk_expr(const Expr* e) {
        if (!e) return;
        walk_path(e->path);
        walk_path(e->parts->type_path);
        if (e->member) out.insert(e->member);
        for (const TypeExpr* ta : e->parts->type_args) walk_type(ta);
        for (const Param& pm : e->parts->params) {
            walk_type(pm.type);
            walk_expr(pm.default_value);
        }
        walk_pat(e->parts->let_pattern);
        for (const MatchArm& a : e->parts->arms) walk_pat(a.pattern);
        each_child(const_cast<Expr*>(e),
                   [&](Expr* ch) { walk_expr(ch); },
                   [&](Block* bl) { walk_block(bl); });
    }
    void walk_item(const Item* it) {
        for (const Attribute& a : it->attributes) {
            walk_path(a.name);
            for (const Arg& g : a.args) walk_expr(g.value);
        }
        for (const GenericParam& g : it->generics) {
            for (const TypeExpr* b : g.bounds) walk_type(b);
            walk_type(g.const_type);
        }
        for (const Param& p : it->params) {
            walk_type(p.type);
            walk_expr(p.default_value);
        }
        walk_type(it->result);
        walk_type(it->error);
        if (it->kind == ItemKind::fn && !it->generics.empty() && it->body) walk_block(it->body);
        for (const FieldDecl& f : it->fields) {
            walk_type(f.type);
            walk_expr(f.default_value);
        }
        for (const VariantDecl& v : it->variants) {
            for (const TypeExpr* t : v.payload) walk_type(t);
            for (const FieldDecl& f : v.fields) {
                walk_type(f.type);
                walk_expr(f.default_value);
            }
            walk_expr(v.value);
        }
        walk_type(it->interface);
        walk_type(it->self_type);
        walk_type(it->type);
        walk_expr(it->value);
        for (const Item* m : it->members) {
            walk_item(m);
            if (m->kind == ItemKind::fn && (!it->generics.empty() || it->kind == ItemKind::interface) && m->body) {
                walk_block(m->body);
            }
        }
    }
};

void collect_item_refs(const Item* it, std::unordered_set<Name>& out) {
    RefCollector{out}.walk_item(it);
}

Stamp safe_stamp(const std::string& path, std::int64_t build_start) {
    Stamp s = stamp_of(path);
    std::int64_t latest = build_start - kRacy;
    if (!s.ok || s.time > latest) return Stamp{0, -1, false};
    return s;
}

// Collects non-generic function body spans from a fully-parsed Module AST (sorted by `begin`).
std::vector<SkippedBody> collect_non_generic_bodies(const Module* m) {
    std::vector<SkippedBody> out;
    auto add_fn = [&](Item* f) {
        if (!f || f->kind != ItemKind::fn || !f->body || !f->generics.empty() || f->generated) return;
        if (f->body->span.file != m->file || f->body->span.begin >= f->body->span.end) return;
        out.push_back({f, f->body->span.begin, f->body->span.end});
    };
    for (Item* it : m->items) {
        if (it->generated) continue;
        if (it->kind == ItemKind::fn) {
            add_fn(it);
        } else if (it->kind == ItemKind::impl && it->generics.empty()) {
            for (Item* mem : it->members) add_fn(mem);
        }
    }
    std::sort(out.begin(), out.end(), [](const SkippedBody& a, const SkippedBody& b) { return a.begin < b.begin; });
    return out;
}

// Strips non-generic bodies from generated code text (for attribute-using modules).
std::string strip_generated_code(std::string_view code, Names& names) {
    if (code.empty()) return {};
    Sources tmp_src;
    Arena tmp_arena;
    Diagnostics tmp_diags(tmp_src);
    std::uint32_t fid = tmp_src.add("<gen>", std::string(code));
    std::vector<SkippedBody> skipped;
    ParseContext pctx{tmp_src, names, tmp_arena, tmp_diags, nullptr};
    (void)parse_file_skip_bodies(pctx, fid, BodySkip::non_generic, skipped);
    if (tmp_diags.has_errors()) return std::string(code);
    return extract_stub_text(code, skipped);
}

}  // namespace

std::string exports_sig_hash(const Program& prog) {
    if (prog.exports.empty()) return {};
    std::vector<std::string> parts;
    parts.reserve(prog.exports.size() * 2 + 1);
    parts.emplace_back("exports-sig");
    for (const Program::Export& ex : prog.exports) {
        parts.emplace_back(ex.fn->c_name);
        parts.emplace_back(ex.type ? ex.type->name : std::string_view{});
    }
    std::vector<std::string_view> views(parts.begin(), parts.end());
    return hash_hex(views);
}

std::string incr_manifest_path(const std::string& cache, const std::vector<std::string_view>& key) {
    std::vector<std::string_view> all;
    all.reserve(key.size() + 1);
    // v2: stubs cached before CLX-775 lost the newline after a raw string.
    // v3: ones cached before it lost the docs a library's header has.
    all.push_back("incr-v3");
    all.insert(all.end(), key.begin(), key.end());
    return (fs::path(cache) / "incr" / (hash_hex(all) + ".inc")).string();
}

std::string extract_stub_text(std::string_view src, const std::vector<SkippedBody>& skipped) {
    std::string out;
    out.reserve(src.size() / 4 + 256);
    // A library's header has the docs of what a module gives C, whether an edit rebuilds the module
    // or not. Nothing else reads a stub's docs, and most of std's text is docs.
    bool docs = src.find("@export_c") != std::string_view::npos || src.find("@repr") != std::string_view::npos;
    std::uint32_t cur = 0;
    for (const SkippedBody& b : skipped) {
        if (b.begin < cur || b.end > src.size()) continue;
        append_stripped_code(out, src.substr(cur, b.begin - cur), docs);
        if (!out.empty() && out.back() == '\n') out.pop_back();
        out += " {}\n";
        cur = b.end;
    }
    if (cur < src.size()) append_stripped_code(out, src.substr(cur), docs);
    return out;
}

// Whether a function says what it may do, which only a build of the whole program checks.
bool module_limits_functions(const Module* m, const Names& names) {
    auto any = [&](const Item* it) {
        for (const Attribute& a : it->attributes) {
            if (a.name.parts.size() == 1 && limits_function(names.text(a.name.parts[0]))) return true;
        }
        return false;
    };
    for (const Item* it : m->items) {
        if (any(it)) return true;
        for (const Item* member : it->members) {
            if (any(member)) return true;
        }
    }
    return false;
}

bool module_has_library_attrs(const Module* m, const Names& names) {
    // Like expanded attributes, target selection changes the source-to-body index mapping.
    if (m->has_target) return true;
    // A library's own attribute named as one of the compiler's, which the module's import picks.
    auto imports = [&](Name name) {
        for (const Item* it : m->items) {
            if (it->kind != ItemKind::import) continue;
            for (const ImportName& n : it->import_names) {
                if ((n.alias ? n.alias : n.name) == name) return true;
            }
        }
        return false;
    };
    auto check_attrs = [&](const Slice<Attribute>& attrs) {
        for (const Attribute& a : attrs) {
            if (a.name.parts.size() != 1) return true;
            std::string_view nm = names.text(a.name.parts[0]);
            if (nm == "attribute") return true;
            if (!is_builtin_attr(nm)) return true;
            if ((limits_function(nm) || nm == "repr") && imports(a.name.parts[0])) return true;
        }
        return false;
    };
    for (const Item* it : m->items) {
        if (it->is_attribute || check_attrs(it->attributes)) return true;
        for (const FieldDecl& f : it->fields) {
            if (check_attrs(f.attributes)) return true;
        }
        for (const VariantDecl& v : it->variants) {
            for (const FieldDecl& f : v.fields) {
                if (check_attrs(f.attributes)) return true;
            }
        }
        for (const Item* mem : it->members) {
            if (mem->is_attribute || check_attrs(mem->attributes)) return true;
        }
    }
    return false;
}

void compute_decl_hashes(const Module* m, const Names& names, std::string_view src,
                         const std::vector<SkippedBody>& skipped, std::string_view gen_stub,
                         std::string& out_pub_hash, std::string& out_local_hash,
                         std::string* out_stub) {
    std::string stub = extract_stub_text(src, skipped);
    out_local_hash = hash_hex({"local-decl-v1", stub, gen_stub});
    if (out_stub) *out_stub = std::move(stub);

    // Map private items and inherent impls by name for transitive pub-interface closure.
    std::unordered_map<Name, std::vector<const Item*>> by_name;
    std::unordered_map<Name, std::vector<const Item*>> impls_by_target;
    for (const Item* it : m->items) {
        if (it->generated) continue;
        if (it->name) by_name[it->name].push_back(it);
        if (it->kind == ItemKind::impl && !it->interface && it->self_type &&
            it->self_type->kind == TypeExprKind::named && !it->self_type->path.parts.empty()) {
            impls_by_target[it->self_type->path.parts[it->self_type->path.parts.size() - 1]].push_back(it);
        }
    }
    std::unordered_set<const Item*> included;
    std::vector<const Item*> work;
    auto add = [&](const Item* it) {
        if (it && included.insert(it).second) work.push_back(it);
    };
    for (const Item* it : m->items) {
        if (it->generated) continue;
        if (it->kind == ItemKind::import || it->is_pub) {
            add(it);
            continue;
        }
        if (it->kind == ItemKind::impl) {
            if (it->interface != nullptr) {
                add(it);
                continue;
            }
            for (const Item* mem : it->members) {
                if (mem->is_pub || (mem->name && names.text(mem->name) == "drop")) {
                    add(it);
                    break;
                }
            }
        }
        if (it->exported || it->export_c || it->on_load || it->is_test) add(it);
    }
    for (std::size_t wi = 0; wi < work.size(); wi++) {
        const Item* cur = work[wi];
        std::unordered_set<Name> refs;
        collect_item_refs(cur, refs);
        if (cur->name) {
            if (auto imp = impls_by_target.find(cur->name); imp != impls_by_target.end()) {
                for (const Item* im : imp->second) add(im);
            }
        }
        for (Name r : refs) {
            if (auto f = by_name.find(r); f != by_name.end()) {
                for (const Item* target : f->second) add(target);
            }
            if (auto imp = impls_by_target.find(r); imp != impls_by_target.end()) {
                for (const Item* im : imp->second) add(im);
            }
        }
    }
    std::vector<std::string> pieces;
    pieces.emplace_back("pub-iface-v1");
    for (const Item* it : m->items) {
        if (it->generated || !included.count(it)) continue;
        if (it->span.file != m->file || it->span.begin >= it->span.end || it->span.end > src.size()) continue;
        pieces.push_back(slice_without_bodies(src, it->span.begin, it->span.end, skipped));
    }
    pieces.emplace_back(gen_stub);
    std::vector<std::string_view> views(pieces.begin(), pieces.end());
    out_pub_hash = hash_hex(views);
}

bool save_incr_manifest(const std::string& path, const IncrManifest& m, bool write_stubs) {
    Writer w;
    w.buf.append(kMagic, 8);
    w.u32(kIncrVersion);
    w.u8(m.check_only ? 1 : 0);
    w.u8(m.had_c_exports ? 1 : 0);
    w.u8(m.has_requirements ? 1 : 0);
    w.str(m.exports_sig_hash);
    w.str(m.expand_answer);
    w.str_vec(m.tests);
    w.u32(static_cast<std::uint32_t>(m.watched_files.size()));
    for (const IncrWatchedFile& wf : m.watched_files) {
        w.str(wf.path);
        w.stamp(wf.stamp);
        w.str(wf.content_hash);
    }
    w.u32(static_cast<std::uint32_t>(m.watched_folders.size()));
    for (const IncrWatchedFile& wf : m.watched_folders) {
        w.str(wf.path);
        w.stamp(wf.stamp);
        w.str(wf.content_hash);
    }
    w.str_vec(m.missing_files);
    w.str_vec(m.library_folders);
    w.u32(static_cast<std::uint32_t>(m.packages.sources.size()));
    for (const ForeignSource& s : m.packages.sources) {
        w.str(s.path);
        w.str(s.language);
        w.str_vec(s.flags);
    }
    for (const std::vector<std::string>* v : {&m.packages.libraries, &m.packages.frameworks, &m.packages.folders,
                                              &m.packages.link_options, &m.packages.source_folders, &m.packages.include_folders}) {
        w.str_vec(*v);
    }
    for (const std::string* s : {&m.info.name, &m.info.version, &m.info.description, &m.info.company, &m.info.copyright}) w.str(*s);
    w.u32(static_cast<std::uint32_t>(m.modules.size()));
    for (const IncrModule& mod : m.modules) {
        w.str(mod.module_name);
        w.str(mod.prefix);
        w.str(mod.path);
        w.str(mod.abs_path);
        w.stamp(mod.stamp);
        w.str(mod.content_hash);
        w.str(mod.pub_interface_hash);
        w.str(mod.local_decl_hash);
        w.u32(mod.stub_offset);
        w.u32(mod.stub_len);
        w.u32(mod.gen_stub_offset);
        w.u32(mod.gen_stub_len);
        w.u8(mod.is_attr_closure ? 1 : 0);
        w.u8(mod.has_attrs ? 1 : 0);
        w.u32(static_cast<std::uint32_t>(mod.imports.size()));
        for (const IncrImportEdge& e : mod.imports) {
            w.str(e.path);
            w.u32(e.target);
        }
        w.u32(mod.shard_count);
        w.u32(static_cast<std::uint32_t>(mod.units.size()));
        for (const IncrUnit& u : mod.units) w.unit(u);
        w.u32(static_cast<std::uint32_t>(mod.fn_entries.size()));
        for (const IncrFnEntry& fe : mod.fn_entries) {
            w.str(fe.fn_name);
            w.str(fe.c_name);
            w.u32(fe.start_line);
            w.str(fe.body_hash);
            w.u32(fe.shard_idx);
            w.str_vec(fe.used_refs);
        }
        w.str_vec(mod.linked_libs);
        w.str_vec(mod.linked_frameworks);
    }
    w.u32(static_cast<std::uint32_t>(m.shared_units.size()));
    for (const IncrUnit& u : m.shared_units) w.unit(u);
    w.str_vec(m.shared_gen_names);
    w.str_vec(m.shared_glue_names);
    w.str_vec(m.external_fn_names);
    w.u32(static_cast<std::uint32_t>(m.embed_units.size()));
    for (const auto& [cn, u] : m.embed_units) {
        w.str(cn);
        w.unit(u);
    }
    w.u64(m.stubs_blob.size());

    fs::path p(path);
    std::error_code ec;
    fs::create_directories(p.parent_path(), ec);
    // Write stubs blob first (only if changed), then manifest atomically, so a manifest never
    // points to a missing or mismatched stubs pack.
    std::string stubs_path = path + ".stubs";
    if (write_stubs || !file_exists(stubs_path)) {
        if (!write_file_atomic(stubs_path, m.stubs_blob)) return false;
    }
    if (!write_file_atomic(path, w.buf)) return false;
    // Trim incremental manifests at most every 30s.
    fs::path mark = p.parent_path() / ".trimmed";
    auto now = fs::file_time_type::clock::now();
    std::error_code tec;
    auto last = fs::last_write_time(mark, tec);
    if (tec) {
        write_file_atomic(mark.string(), "");
    } else if (now - last >= std::chrono::seconds(30)) {
        fs::last_write_time(mark, now, tec);
        trim_cache(p.parent_path().string(), 128, std::uintmax_t{256} << 20);
    }
    return true;
}

bool load_incr_manifest(const std::string& path, IncrManifest& out) {
    std::string raw;
    if (!read_file(path, raw)) return false;
    if (raw.size() < 12 || std::memcmp(raw.data(), kMagic, 8) != 0) return false;
    Reader r{raw, 8, true};
    if (r.u32() != kIncrVersion) return false;
    out = IncrManifest{};
    out.check_only = r.u8() != 0;
    out.had_c_exports = r.u8() != 0;
    out.has_requirements = r.u8() != 0;
    out.exports_sig_hash = r.str();
    out.expand_answer = r.str();
    out.tests = r.str_vec();
    std::uint32_t n_wf = r.u32();
    if (!r.ok || n_wf > 1'000'000) return false;
    out.watched_files.resize(n_wf);
    for (std::uint32_t i = 0; i < n_wf && r.ok; i++) {
        out.watched_files[i].path = r.str();
        out.watched_files[i].stamp = r.stamp();
        out.watched_files[i].content_hash = r.str();
    }
    std::uint32_t n_wd = r.u32();
    if (!r.ok || n_wd > 1'000'000) return false;
    out.watched_folders.resize(n_wd);
    for (std::uint32_t i = 0; i < n_wd && r.ok; i++) {
        out.watched_folders[i].path = r.str();
        out.watched_folders[i].stamp = r.stamp();
        out.watched_folders[i].content_hash = r.str();
    }
    out.missing_files = r.str_vec();
    out.library_folders = r.str_vec();
    std::uint32_t n_cs = r.u32();
    if (!r.ok || n_cs > 1'000'000) return false;
    out.packages.sources.resize(n_cs);
    for (std::uint32_t i = 0; i < n_cs && r.ok; i++) {
        out.packages.sources[i].path = r.str();
        out.packages.sources[i].language = r.str();
        out.packages.sources[i].flags = r.str_vec();
    }
    for (std::vector<std::string>* v : {&out.packages.libraries, &out.packages.frameworks, &out.packages.folders,
                                        &out.packages.link_options, &out.packages.source_folders, &out.packages.include_folders}) {
        *v = r.str_vec();
    }
    for (std::string* s : {&out.info.name, &out.info.version, &out.info.description, &out.info.company, &out.info.copyright}) *s = r.str();
    std::uint32_t n_mods = r.u32();
    if (!r.ok || n_mods > 1'000'000) return false;
    out.modules.resize(n_mods);
    for (std::uint32_t i = 0; i < n_mods && r.ok; i++) {
        IncrModule& mod = out.modules[i];
        mod.module_name = r.str();
        mod.prefix = r.str();
        mod.path = r.str();
        mod.abs_path = r.str();
        mod.stamp = r.stamp();
        mod.content_hash = r.str();
        mod.pub_interface_hash = r.str();
        mod.local_decl_hash = r.str();
        mod.stub_offset = r.u32();
        mod.stub_len = r.u32();
        mod.gen_stub_offset = r.u32();
        mod.gen_stub_len = r.u32();
        mod.is_attr_closure = r.u8() != 0;
        mod.has_attrs = r.u8() != 0;
        std::uint32_t n_imp = r.u32();
        if (!r.ok || n_imp > 100'000) return false;
        mod.imports.resize(n_imp);
        for (std::uint32_t j = 0; j < n_imp && r.ok; j++) {
            mod.imports[j].path = r.str();
            mod.imports[j].target = r.u32();
        }
        mod.shard_count = r.u32();
        std::uint32_t n_u = r.u32();
        if (!r.ok || n_u > 100'000) return false;
        mod.units.resize(n_u);
        for (std::uint32_t j = 0; j < n_u && r.ok; j++) mod.units[j] = r.unit();
        std::uint32_t n_fe = r.u32();
        if (!r.ok || n_fe > 1'000'000) return false;
        mod.fn_entries.resize(n_fe);
        for (std::uint32_t j = 0; j < n_fe && r.ok; j++) {
            mod.fn_entries[j].fn_name = r.str();
            mod.fn_entries[j].c_name = r.str();
            mod.fn_entries[j].start_line = r.u32();
            mod.fn_entries[j].body_hash = r.str();
            mod.fn_entries[j].shard_idx = r.u32();
            mod.fn_entries[j].used_refs = r.str_vec();
        }
        mod.linked_libs = r.str_vec();
        mod.linked_frameworks = r.str_vec();
    }
    std::uint32_t n_su = r.u32();
    if (!r.ok || n_su > 100'000) return false;
    out.shared_units.resize(n_su);
    for (std::uint32_t i = 0; i < n_su && r.ok; i++) out.shared_units[i] = r.unit();
    out.shared_gen_names = r.str_vec();
    out.shared_glue_names = r.str_vec();
    out.external_fn_names = r.str_vec();
    std::uint32_t n_eu = r.u32();
    if (!r.ok || n_eu > 100'000) return false;
    out.embed_units.resize(n_eu);
    for (std::uint32_t i = 0; i < n_eu && r.ok; i++) {
        out.embed_units[i].first = r.str();
        out.embed_units[i].second = r.unit();
    }
    std::uint64_t expected_stubs_size = r.u64();
    if (!r.ok || r.pos != raw.size()) return false;
    if (!read_file(path + ".stubs", out.stubs_blob)) return false;
    if (out.stubs_blob.size() != expected_stubs_size) return false;
    return true;
}

IncrManifest build_incr_manifest(
    const Program& prog,
    const Sources& sources,
    const Names& names,
    bool check_only,
    std::int64_t build_start,
    const std::string& expand_answer,
    const std::unordered_set<const Module*>& attr_closure_mods,
    const std::unordered_map<const Module*, std::string>& generated_by_mod,
    const std::vector<std::string>& watched_files,
    const std::vector<std::string>& watched_folders,
    const std::vector<std::string>& missing_files,
    const std::vector<std::string>& library_folders,
    const IncrementalCheck& incr_check,
    const IncrementalEmit* incr_emit,
    const std::vector<CFile>* c_files,
    const BuildResult* build_res,
    std::string_view os_name) {
    IncrManifest m;
    m.check_only = check_only;
    m.had_c_exports = !prog.c_exports.empty();
    m.exports_sig_hash = exports_sig_hash(prog);
    m.expand_answer = expand_answer;
    for (const Module* mod : prog.modules) {
        for (const Item* it : mod->items) {
            // What a function may depend on is found in the whole program's C.
            bool limits = it->effects_said || it->contracts;
            for (const Item* member : it->members) limits = limits || member->effects_said || member->contracts;
            if (!it->require_message.empty() || limits) m.has_requirements = true;
        }
        // Every module's C is another with std.schedule than without.
        if (dotted(mod->name.parts, names) == "std.schedule") m.has_requirements = true;
    }
    for (const Item* t : prog.tests) m.tests.emplace_back(names.text(t->name));
    m.missing_files = missing_files;
    m.library_folders = library_folders;
    for (const std::string& wf : watched_files) {
        Stamp s = stamp_of(wf);
        std::string ch;
        if (s.ok && s.time > build_start - kRacy) {
            std::string txt;
            if (read_file(wf, txt)) ch = hash_hex({txt});
            s = Stamp{0, -1, false};
        }
        m.watched_files.push_back({wf, s, std::move(ch)});
    }
    for (const std::string& wd : watched_folders) {
        m.watched_folders.push_back({wd, stamp_of(wd), dir_listing_hash(wd)});
    }

    // Index non-builtin modules in DFS post-order.
    std::vector<Module*> real_mods;
    std::unordered_map<const Module*, std::uint32_t> mod_idx;
    for (Module* mod : prog.modules) {
        if (mod->builtin) continue;
        mod_idx[mod] = static_cast<std::uint32_t>(real_mods.size());
        real_mods.push_back(mod);
    }

    // Group compiled units by owner tag.
    std::unordered_map<std::string, std::vector<IncrUnit>> units_by_prefix;
    if (!check_only && incr_emit && c_files && build_res &&
        c_files->size() == build_res->units.size() &&
        c_files->size() == incr_emit->out_unit_owner.size()) {
        for (std::size_t i = 0; i < c_files->size(); i++) {
            const std::string& owner = incr_emit->out_unit_owner[i];
            IncrUnit u{(*c_files)[i].name, build_res->units[i].obj_path,
                       build_res->units[i].content_hash, build_res->units[i].rt_mask};
            if (owner == "__gen__" || owner == "__glue__" || owner == "__inc_gen__" || owner == "__inc_glue__") {
                m.shared_units.push_back(std::move(u));
            } else if (owner == "__embed__") {
                auto ei = incr_emit->out_embed_consts.find((*c_files)[i].name);
                if (ei != incr_emit->out_embed_consts.end()) {
                    m.embed_units.emplace_back(ei->second, std::move(u));
                }
            } else if (owner.compare(0, 6, "__grp_") == 0) {
                auto gi = incr_emit->out_group_members.find(owner);
                if (gi != incr_emit->out_group_members.end()) {
                    for (const std::string& mp : gi->second) units_by_prefix[mp].push_back(u);
                }
            } else {
                units_by_prefix[owner].push_back(std::move(u));
            }
        }
        m.shared_gen_names = incr_emit->out_shared_gens;
        m.shared_glue_names = incr_emit->out_shared_glue;
        m.external_fn_names = incr_emit->out_external_fns;
    }

    // Compute per-module stubs, hashes, and large-file fn entries in parallel.
    std::size_t n = real_mods.size();
    m.modules.resize(n);
    std::vector<std::string> stub_texts(n);
    std::vector<std::string> gen_stub_texts(n);

    auto process_mod = [&](std::size_t i, Names& local_names) {
        Module* mod = real_mods[i];
        IncrModule& im = m.modules[i];
        const SourceFile& sf = sources.file(mod->file);
        im.module_name = dotted(mod->name.parts, names);
        im.prefix = std::string(mod->prefix);
        im.path = sf.path;
        im.abs_path = absolute_path(sf.path);
        im.stamp = safe_stamp(im.abs_path, build_start);
        im.content_hash = hash_hex({sf.text});
        im.is_attr_closure = attr_closure_mods.count(mod) != 0;
        im.has_attrs = module_has_library_attrs(mod, names);

        for (const Item* it : mod->items) {
            if (it->kind != ItemKind::import || !it->imported || it->generated) continue;
            auto ti = mod_idx.find(it->imported);
            if (ti == mod_idx.end()) continue;
            im.imports.push_back({dotted(it->import_path.parts, names), ti->second});
        }
        // Per-module @link libraries/frameworks used by this module's declarations.
        for (const Program::Link& l : prog.links) {
            if (l.item->module != mod) continue;
            if (!l.os.empty() && l.os != os_name) continue;
            if (l.framework && os_name != "macos" && os_name != "ios") continue;
            bool called = l.item->used;
            for (const Item* mem : l.item->members) called = called || mem->used;
            if (!called) continue;
            auto& dst = l.framework ? im.linked_frameworks : im.linked_libs;
            std::string nm(l.name);
            if (std::find(dst.begin(), dst.end(), nm) == dst.end()) dst.push_back(std::move(nm));
        }

        std::vector<SkippedBody> skipped = collect_non_generic_bodies(mod);
        stub_texts[i] = extract_stub_text(sf.text, skipped);
        if (auto gi = generated_by_mod.find(mod); gi != generated_by_mod.end() && !gi->second.empty()) {
            gen_stub_texts[i] = strip_generated_code(gi->second, local_names);
        }
        compute_decl_hashes(mod, names, sf.text, skipped, gen_stub_texts[i],
                            im.pub_interface_hash, im.local_decl_hash);

        if (incr_emit) {
            if (auto si = incr_emit->out_mod_shards.find(im.prefix); si != incr_emit->out_mod_shards.end()) {
                im.shard_count = static_cast<std::uint32_t>(si->second);
            }
        }
        if (auto ui = units_by_prefix.find(im.prefix); ui != units_by_prefix.end()) {
            im.units = std::move(ui->second);
        }
        bool is_std = !mod->name.parts.empty() && names.text(mod->name.parts[0]) == "std";
        if (!is_std && sf.text.size() > kLargeModuleBytes) {
            im.fn_entries.reserve(skipped.size());
            for (const SkippedBody& b : skipped) {
                IncrFnEntry fe;
                fe.fn_name = b.fn->name ? std::string(names.text(b.fn->name)) : std::string();
                fe.c_name = std::string(b.fn->c_name);
                fe.start_line = sf.position(b.begin).first;
                fe.body_hash = hash_hex({std::string_view(sf.text).substr(b.begin, b.end - b.begin)});
                if (incr_emit && im.shard_count > 1) {
                    if (auto fs = incr_emit->out_fn_shards.find(fe.c_name); fs != incr_emit->out_fn_shards.end()) {
                        fe.shard_idx = static_cast<std::uint32_t>(fs->second);
                    }
                }
                if (auto ur = incr_check.fn_used_refs.find(fe.c_name); ur != incr_check.fn_used_refs.end()) {
                    fe.used_refs = ur->second;
                }
                im.fn_entries.push_back(std::move(fe));
            }
        }
    };

    unsigned nt = n >= 16 ? std::min<unsigned>(static_cast<unsigned>(n / 4), job_count()) : 1;
    if (nt <= 1) {
        Names local_names;
        for (std::size_t i = 0; i < n; i++) process_mod(i, local_names);
    } else {
        std::atomic<std::size_t> next{0};
        std::vector<std::thread> workers;
        workers.reserve(nt);
        for (unsigned w = 0; w < nt; w++) {
            workers.emplace_back([&] {
                Names local_names;
                for (;;) {
                    std::size_t i = next.fetch_add(4, std::memory_order_relaxed);
                    if (i >= n) break;
                    std::size_t hi = std::min(i + 4, n);
                    for (std::size_t k = i; k < hi; k++) process_mod(k, local_names);
                }
            });
        }
        for (auto& w : workers) w.join();
    }

    // Pack all stubs into one contiguous blob for single-read startup.
    std::size_t total_blob = 0;
    for (std::size_t i = 0; i < n; i++) total_blob += stub_texts[i].size() + gen_stub_texts[i].size();
    m.stubs_blob.reserve(total_blob);
    for (std::size_t i = 0; i < n; i++) {
        m.modules[i].stub_offset = static_cast<std::uint32_t>(m.stubs_blob.size());
        m.modules[i].stub_len = static_cast<std::uint32_t>(stub_texts[i].size());
        m.stubs_blob.append(stub_texts[i]);
        m.modules[i].gen_stub_offset = static_cast<std::uint32_t>(m.stubs_blob.size());
        m.modules[i].gen_stub_len = static_cast<std::uint32_t>(gen_stub_texts[i].size());
        m.stubs_blob.append(gen_stub_texts[i]);
    }
    return m;
}

IncrPlan plan_incremental(const IncrManifest& manifest, bool check_only,
                          const std::string* stdin_path, const std::string* stdin_text) {
    IncrPlan plan;
    auto fail = [&](std::string reason) {
        plan.fallback_reason = std::move(reason);
        return plan;
    };
    if (manifest.modules.empty()) return fail("empty manifest");
    if (!check_only && manifest.check_only) return fail("manifest is check-only");

    // 1. Validate global watched files, folders, missing paths, and expansion cache file.
    if (!manifest.expand_answer.empty() && !stamp_of(manifest.expand_answer).ok) return fail("expand answer missing");
    for (const IncrWatchedFile& wf : manifest.watched_files) {
        Stamp cur = stamp_of(wf.path);
        if (!cur.ok) return fail("watched file missing: " + wf.path);
        if (wf.stamp.ok) {
            if (cur.size != wf.stamp.size || cur.time != wf.stamp.time) {
                std::string txt;
                if (wf.content_hash.empty() || !read_file(wf.path, txt) || hash_hex({txt}) != wf.content_hash) {
                    return fail("watched file changed: " + wf.path);
                }
            }
        } else {
            if (wf.content_hash.empty()) return fail("watched file unhashed: " + wf.path);
            std::string txt;
            if (!read_file(wf.path, txt) || hash_hex({txt}) != wf.content_hash) {
                return fail("watched file changed: " + wf.path);
            }
        }
    }
    for (const IncrWatchedFile& wd : manifest.watched_folders) {
        Stamp cur = stamp_of(wd.path);
        if (!cur.ok || !wd.stamp.ok) return fail("watched folder missing: " + wd.path);
        if (cur.time != wd.stamp.time) {
            // Atomic editor saves (`sed -i`, vim, VS Code) bump the parent directory's mtime
            // without adding or removing any `.calx` / subdir entries. Verify listing hash.
            if (wd.content_hash.empty() || dir_listing_hash(wd.path) != wd.content_hash) {
                return fail("watched folder listing changed: " + wd.path);
            }
        }
    }
    for (const std::string& miss : manifest.missing_files) {
        if (stamp_of(miss).ok) return fail("previously missing file appeared: " + miss);
    }

    // 2. Stat every module file in parallel; read & content-hash any whose stamp changed or was racy.
    std::string stdin_abs = stdin_path ? absolute_path(*stdin_path) : std::string();
    std::size_t mod_n = manifest.modules.size();
    struct ModCheck {
        bool missing = false;
        bool changed = false;
        std::string text;
        std::string hash;
        Stamp stamp;
    };
    std::vector<ModCheck> checks(mod_n);
    auto check_mod = [&](std::size_t i) {
        const IncrModule& mod = manifest.modules[i];
        if (stdin_text && mod.abs_path == stdin_abs) {
            std::string h = hash_hex({*stdin_text});
            if (h != mod.content_hash) {
                checks[i].changed = true;
                checks[i].text = *stdin_text;
                checks[i].hash = std::move(h);
                checks[i].stamp = Stamp{0, -1, false};
            }
            return;
        }
        Stamp cur = stamp_of(mod.abs_path);
        if (!cur.ok) { checks[i].missing = true; return; }
        if (mod.stamp.ok && cur.size == mod.stamp.size && cur.time == mod.stamp.time) return;
        std::string text;
        if (!read_file(mod.abs_path, text)) { checks[i].missing = true; return; }
        std::string h = hash_hex({text});
        if (h == mod.content_hash) return;
        checks[i].changed = true;
        checks[i].text = std::move(text);
        checks[i].hash = std::move(h);
        checks[i].stamp = cur;
    };
    unsigned sthreads = mod_n >= 32 ? std::min<unsigned>(static_cast<unsigned>(mod_n / 8), std::min(12u, std::max(1u, std::thread::hardware_concurrency()))) : 1;
    if (sthreads <= 1) {
        for (std::size_t i = 0; i < mod_n; i++) check_mod(i);
    } else {
        std::atomic<std::size_t> next{0};
        std::vector<std::thread> workers;
        workers.reserve(sthreads);
        for (unsigned t = 0; t < sthreads; t++) {
            workers.emplace_back([&] {
                for (;;) {
                    std::size_t i = next.fetch_add(1, std::memory_order_relaxed);
                    if (i >= mod_n) break;
                    check_mod(i);
                }
            });
        }
        for (auto& w : workers) w.join();
    }
    std::vector<std::size_t> changed;
    for (std::size_t i = 0; i < mod_n; i++) {
        if (checks[i].missing) return plan;  // deleted file -> full rebuild
        if (checks[i].changed) {
            changed.push_back(i);
            plan.changed_texts[i] = std::move(checks[i].text);
            plan.changed_hashes[i] = std::move(checks[i].hash);
            plan.changed_stamps[i] = checks[i].stamp;
        }
    }

    if (changed.empty()) {
        // Every module content is identical (e.g. touched mtime only). Fall back to full if no
        // BuildRecord matched — or return valid empty? Better: if nothing changed and we're here,
        // fall back so BuildRecord gets refreshed.
        return plan;
    }
    plan.any_changed = true;
    // A change anywhere can take away the name an attribute's `require_use` asked for (CLX-713).
    if (manifest.has_requirements) return fail("an attribute requires uses");

    // 3. Build reverse import adjacency list for transitive invalidation.
    std::size_t n = manifest.modules.size();
    std::vector<std::vector<std::size_t>> rev_imports(n);
    for (std::size_t i = 0; i < n; i++) {
        for (const IncrImportEdge& e : manifest.modules[i].imports) {
            if (e.target < n) rev_imports[e.target].push_back(i);
        }
    }

    // 4. Classify each changed module via fast body-skipping parse.
    bool any_decl_changed = false;
    for (std::size_t idx : changed) {
        const IncrModule& mod = manifest.modules[idx];
        // Any edit to an attribute-defining or attribute-using module falls back to full build
        // so attribute expansion always runs cleanly with real sources.
        if (mod.is_attr_closure || mod.has_attrs) return fail("attr module changed: " + mod.module_name);
        const std::string& text = plan.changed_texts.at(idx);

        Sources tmp_src;
        Names tmp_names;
        Arena tmp_arena;
        Diagnostics tmp_diags(tmp_src);
        std::uint32_t fid = tmp_src.add(mod.path, text);
        std::vector<SkippedBody> skipped;
        ParseContext pctx{tmp_src, tmp_names, tmp_arena, tmp_diags, nullptr};
        Module* parsed = parse_file_skip_bodies(pctx, fid, BodySkip::non_generic, skipped);
        if (tmp_diags.has_errors()) {
            // Syntax error in changed module: fall back to full so full parse reports exact diagnostics.
            return fail("syntax error in changed module: " + mod.module_name);
        }
        if (module_has_library_attrs(parsed, tmp_names)) return fail("new library attr in: " + mod.module_name);
        if (module_limits_functions(parsed, tmp_names)) return fail("new limit on a function in: " + mod.module_name);
        if (!parsed->name.parts.empty() && dotted(parsed->name.parts, tmp_names) != mod.module_name) {
            return fail("module name changed: " + mod.module_name);
        }

        // Verify direct import list is unchanged (otherwise module graph topology may change).
        std::vector<std::string> new_imports;
        for (const Item* it : parsed->items) {
            if (it->kind == ItemKind::import) new_imports.push_back(dotted(it->import_path.parts, tmp_names));
        }
        if (new_imports.size() != mod.imports.size()) return fail("import count changed: " + mod.module_name);
        for (std::size_t j = 0; j < new_imports.size(); j++) {
            if (new_imports[j] != mod.imports[j].path) return fail("import changed: " + mod.module_name);
        }

        std::string_view gen_stub = mod.gen_stub_len > 0
                                        ? std::string_view(manifest.stubs_blob).substr(mod.gen_stub_offset, mod.gen_stub_len)
                                        : std::string_view{};
        std::string new_pub, new_local, new_stub;
        compute_decl_hashes(parsed, tmp_names, text, skipped, gen_stub, new_pub, new_local, &new_stub);
        plan.new_pub_hashes[idx] = new_pub;
        plan.new_local_hashes[idx] = new_local;
        if (new_local != mod.local_decl_hash) plan.new_stub_texts[idx] = std::move(new_stub);

        plan.dirty_set.insert(idx);
        if (new_pub != mod.pub_interface_hash) {
            any_decl_changed = true;
            // Transitive reverse-import closure.
            std::vector<std::size_t> q = {idx};
            for (std::size_t qi = 0; qi < q.size(); qi++) {
                for (std::size_t dep : rev_imports[q[qi]]) {
                    if (manifest.modules[dep].has_attrs || manifest.modules[dep].is_attr_closure) return plan;
                    if (plan.dirty_set.insert(dep).second) q.push_back(dep);
                }
            }
        } else if (new_local != mod.local_decl_hash) {
            any_decl_changed = true;
        } else if (text.size() > kLargeModuleBytes && !mod.fn_entries.empty() && skipped.size() == mod.fn_entries.size()) {
            // Tier 2: pure body edit inside a module that was large and still is. One that no longer
            // is gets made whole, as the ownership pass looks further in it (`Rooms`).
            const SourceFile& sf = tmp_src.file(fid);
            bool names_match = true;
            std::vector<IncrFnEntry> updated = mod.fn_entries;
            std::unordered_set<std::size_t> changed_fns;
            std::unordered_set<std::size_t> dirty_shards;
            for (std::size_t k = 0; k < skipped.size(); k++) {
                std::string nm = skipped[k].fn->name ? std::string(tmp_names.text(skipped[k].fn->name)) : std::string();
                if (nm != mod.fn_entries[k].fn_name) {
                    names_match = false;
                    break;
                }
                std::uint32_t sl = sf.position(skipped[k].begin).first;
                std::string bh = hash_hex({std::string_view(text).substr(skipped[k].begin, skipped[k].end - skipped[k].begin)});
                updated[k].start_line = sl;
                updated[k].body_hash = bh;
                if (bh != mod.fn_entries[k].body_hash) {
                    changed_fns.insert(k);
                    dirty_shards.insert(mod.fn_entries[k].shard_idx);
                } else if (!check_only && sl != mod.fn_entries[k].start_line) {
                    dirty_shards.insert(mod.fn_entries[k].shard_idx);
                }
            }
            if (names_match && !changed_fns.empty()) {
                bool use_partial = check_only || (mod.shard_count > 1 && dirty_shards.size() * 2 < mod.shard_count);
                if (use_partial) {
                    IncrPlan::PartialInfo pi;
                    pi.is_partial = true;
                    pi.dirty_shards = std::move(dirty_shards);
                    pi.updated_fn_entries = std::move(updated);
                    for (std::size_t k = 0; k < skipped.size(); k++) {
                        bool fn_dirty = check_only ? (changed_fns.count(k) != 0)
                                                   : (pi.dirty_shards.count(mod.fn_entries[k].shard_idx) != 0);
                        if (fn_dirty) {
                            pi.dirty_fn_positions.insert(k);
                        } else {
                            for (const std::string& ref : mod.fn_entries[k].used_refs) {
                                pi.seeded_used_names.insert(ref);
                            }
                        }
                    }
                    plan.partial[idx] = std::move(pi);
                }
            }
        }
    }

    // Soundness guard for build mode: if any declaration changed and shared generic/glue `.o`
    // units exist, fall back to full build so no shared glue/generic has stale struct layouts.
    if (!check_only && any_decl_changed && !manifest.shared_units.empty()) return fail("decl changed with shared units");

    // In build mode, if a dirty module belongs to a grouped small-module unit (`__cx_grp_N.c`),
    // mark all sibling modules in that same group dirty so the group re-emits completely.
    if (!check_only) {
        std::unordered_set<std::string> dirty_groups;
        for (std::size_t idx : plan.dirty_set) {
            for (const IncrUnit& u : manifest.modules[idx].units) {
                if (u.name.compare(0, 9, "__cx_grp_") == 0) dirty_groups.insert(u.name);
            }
        }
        if (!dirty_groups.empty()) {
            for (std::size_t j = 0; j < n; j++) {
                for (const IncrUnit& u : manifest.modules[j].units) {
                    if (dirty_groups.count(u.name)) {
                        plan.dirty_set.insert(j);
                        plan.partial.erase(j);
                        break;
                    }
                }
            }
        }
    }

    // If more than half of the modules are full-dirty, a full build is faster and refreshes everything.
    if ((plan.dirty_set.size() - plan.partial.size()) * 2 > n) return fail("too many dirty modules");

    // 5. For build mode, verify all reused `.o` files still exist on disk.
    if (!check_only) {
        std::unordered_set<std::string> seen_prebuilt_objs;
        auto add_prebuilt = [&](const IncrUnit& u) {
            if (seen_prebuilt_objs.insert(u.obj_path).second) {
                plan.prebuilt_units.push_back({u.obj_path, u.content_hash, u.rt_mask});
            }
        };
        for (const IncrUnit& su : manifest.shared_units) {
            if (!file_exists(su.obj_path)) return plan;
            add_prebuilt(su);
        }
        for (const std::string& gn : manifest.shared_gen_names) plan.cached_shared_gens.insert(gn);
        for (const std::string& gl : manifest.shared_glue_names) plan.cached_shared_glue.insert(gl);
        for (const auto& [cn, eu] : manifest.embed_units) {
            if (!file_exists(eu.obj_path)) return plan;
            add_prebuilt(eu);
            plan.cached_embeds.insert(cn);
        }
        std::unordered_set<std::string> missing_groups;
        for (std::size_t i = 0; i < n; i++) {
            const IncrModule& mod = manifest.modules[i];
            if (!plan.dirty_set.count(i)) {
                bool all_present = true;
                for (const IncrUnit& u : mod.units) {
                    if (!file_exists(u.obj_path)) {
                        all_present = false;
                        if (u.name.compare(0, 9, "__cx_grp_") == 0) missing_groups.insert(u.name);
                        break;
                    }
                }
                if (!all_present) {
                    plan.dirty_set.insert(i);
                } else {
                    for (const IncrUnit& u : mod.units) add_prebuilt(u);
                    for (const std::string& l : mod.linked_libs) plan.clean_linked_libs.push_back(l);
                    for (const std::string& fw : mod.linked_frameworks) plan.clean_linked_frameworks.push_back(fw);
                }
            } else if (auto pit = plan.partial.find(i); pit != plan.partial.end() && pit->second.is_partial) {
                // Verify all clean shards of the partial module exist.
                bool clean_shards_ok = true;
                std::vector<IncrUnit> shard_prebuilt;
                for (const IncrUnit& u : mod.units) {
                    // Shard file name is `<prefix>__s<idx>.c`.
                    auto pos = u.name.rfind("__s");
                    if (pos == std::string::npos) {
                        clean_shards_ok = false;
                        break;
                    }
                    std::size_t sidx = static_cast<std::size_t>(std::strtoull(u.name.c_str() + pos + 3, nullptr, 10));
                    if (pit->second.dirty_shards.count(sidx)) continue;
                    if (!file_exists(u.obj_path)) {
                        clean_shards_ok = false;
                        break;
                    }
                    shard_prebuilt.push_back(u);
                }
                if (!clean_shards_ok) {
                    plan.partial.erase(pit);
                } else {
                    for (const IncrUnit& u : shard_prebuilt) add_prebuilt(u);
                }
            }
        }
        if (!missing_groups.empty()) {
            for (std::size_t j = 0; j < n; j++) {
                for (const IncrUnit& u : manifest.modules[j].units) {
                    if (missing_groups.count(u.name)) {
                        plan.dirty_set.insert(j);
                        plan.partial.erase(j);
                        break;
                    }
                }
            }
        }
        if ((plan.dirty_set.size() - plan.partial.size()) * 2 > n) return fail("too many dirty modules");
    }

    for (std::size_t i = 0; i < n; i++) {
        if (!plan.dirty_set.count(i)) continue;
        // Its source alone lacks the code its attributes generated.
        if (manifest.modules[i].has_attrs) return fail("attr module to emit again: " + manifest.modules[i].module_name);
        plan.dirty_indices.push_back(i);
    }
    plan.valid = true;
    return plan;
}

bool load_incremental_modules(const IncrManifest& manifest, const IncrPlan& plan,
                              ParseContext ctx, Sources& sources,
                              std::vector<Module*>& out_modules,
                              IncrementalCheck& out_incr_check,
                              IncrementalEmit* out_incr_emit) {
    std::size_t n = manifest.modules.size();
    // 1. Register std.core + all N module source files (stubs for clean, full text for dirty).
    std::uint32_t core_fid = sources.add("<core>", std::string(core_module_source()));
    std::vector<std::uint32_t> fids(n, 0);
    std::vector<std::uint32_t> gen_fids(n, 0);
    for (std::size_t i = 0; i < n; i++) {
        const IncrModule& mod = manifest.modules[i];
        if (!plan.dirty_set.count(i)) {
            std::string stub(manifest.stubs_blob.data() + mod.stub_offset, mod.stub_len);
            fids[i] = sources.add(mod.path, std::move(stub));
            if (mod.gen_stub_len > 0) {
                std::string gstub(manifest.stubs_blob.data() + mod.gen_stub_offset, mod.gen_stub_len);
                gen_fids[i] = sources.add_generated(mod.path + ".gen", std::move(gstub), Span{fids[i], 0, 0},
                                                    "cached attribute stub");
            }
        } else {
            auto ct = plan.changed_texts.find(i);
            if (ct != plan.changed_texts.end()) {
                fids[i] = sources.add(mod.path, ct->second);
            } else {
                std::string text;
                if (!read_file(mod.abs_path, text)) return false;
                fids[i] = sources.add(mod.path, std::move(text));
            }
        }
    }

    // 2. Parse std.core and all N modules in parallel (partial large dirty modules parse only dirty fns).
    Module* core_mod = parse_file(ctx, core_fid);
    core_mod->builtin = true;
    core_mod->is_stub = true;

    std::vector<Module*> mods(n, nullptr);
    unsigned hw = job_count();
    unsigned nt = n >= 8 ? std::min<unsigned>(static_cast<unsigned>(n / 2), hw) : 1;

    // The functions of one file that are parsed once every file's declarations are.
    struct Later {
        std::size_t module = 0;
        std::uint32_t file_id = 0;
        std::vector<SkippedBody> bodies;
    };
    struct ParseWorker {
        Arena arena;
        std::vector<std::pair<std::size_t, std::unique_ptr<Diagnostics>>> diags;
        std::vector<Later> later;
    };
    std::vector<ParseWorker> workers(nt);
    auto parse_one = [&](std::size_t i, Arena& arena, Diagnostics& d, std::vector<Later>* later) {
        ParseContext wctx{sources, ctx.names, arena, d, nullptr, ctx.wasm32};
        const IncrModule& im = manifest.modules[i];
        auto parse_whole = [&](std::uint32_t file_id) {
            if (!later) return parse_file(wctx, file_id);
            Later l{i, file_id, {}};
            Module* m = parse_file(wctx, file_id, &l.bodies);
            if (!l.bodies.empty()) later->push_back(std::move(l));
            return m;
        };
        auto pit = plan.partial.find(i);
        if (pit != plan.partial.end() && pit->second.is_partial) {
            std::vector<SkippedBody> skipped;
            Module* m = parse_file_skip_bodies(wctx, fids[i], BodySkip::non_generic, skipped);
            std::vector<SkippedBody> dirty_bodies;
            for (std::size_t k = 0; k < skipped.size(); k++) {
                if (pit->second.dirty_fn_positions.count(k)) {
                    dirty_bodies.push_back(skipped[k]);
                } else {
                    skipped[k].fn->body_skipped = true;
                }
            }
            if (later) later->push_back({i, fids[i], std::move(dirty_bodies)});
            else parse_deferred_bodies({{wctx, fids[i], std::move(dirty_bodies)}});
            m->is_stub = false;
            mods[i] = m;
        } else {
            Module* m = parse_whole(fids[i]);
            m->is_stub = !plan.dirty_set.count(i);
            if (gen_fids[i] != 0) {
                Module* gm = parse_whole(gen_fids[i]);
                select_targets(wctx, gm);
                std::vector<Item*> combined(m->items.begin(), m->items.end());
                for (Item* git : gm->items) {
                    git->generated = true;
                    for (Item* mem : git->members) mem->generated = true;
                    combined.push_back(git);
                }
                m->items = arena.copy(combined);
            }
            mods[i] = m;
        }
        // The whole build's name: a file may have no `module` line, and a package's leaves its name out.
        if (!im.module_name.empty()) {
            std::vector<Name> parts;
            std::size_t a = 0;
            while (a <= im.module_name.size()) {
                std::size_t dot = im.module_name.find('.', a);
                if (dot == std::string::npos) dot = im.module_name.size();
                parts.push_back(ctx.names.intern(std::string_view(im.module_name).substr(a, dot - a)));
                a = dot + 1;
            }
            mods[i]->name.parts = arena.copy(parts);
        }
    };

    if (nt <= 1) {
        for (std::size_t i = 0; i < n; i++) parse_one(i, ctx.arena, ctx.diags, nullptr);
    } else {
        // LPT order: parse largest files/stubs first to prevent tail stragglers.
        std::vector<std::size_t> order(n);
        for (std::size_t i = 0; i < n; i++) order[i] = i;
        std::sort(order.begin(), order.end(), [&](std::size_t a, std::size_t b) {
            return sources.file(fids[a]).text.size() > sources.file(fids[b]).text.size();
        });
        std::atomic<std::size_t> next{0};
        ctx.names.set_parallel(true);
        std::vector<std::thread> threads;
        threads.reserve(nt);
        for (unsigned w = 0; w < nt; w++) {
            threads.emplace_back([&, w] {
                ParseWorker& wk = workers[w];
                Diagnostics d(sources);
                for (;;) {
                    std::size_t pos = next.fetch_add(1, std::memory_order_relaxed);
                    if (pos >= n) break;
                    std::size_t i = order[pos];
                    parse_one(i, wk.arena, d, &wk.later);
                    if (!d.all().empty()) {
                        wk.diags.emplace_back(i, std::make_unique<Diagnostics>(std::move(d)));
                        std::destroy_at(&d);
                        std::construct_at(&d, sources);
                    }
                }
            });
        }
        for (auto& th : threads) th.join();
        ctx.names.set_parallel(false);
        std::vector<std::pair<std::size_t, std::unique_ptr<Diagnostics>>> all_d;
        for (ParseWorker& wk : workers) {
            ctx.arena.adopt(std::move(wk.arena));
            for (auto& p : wk.diags) all_d.push_back(std::move(p));
        }
        std::vector<DeferredFile> files;
        for (ParseWorker& wk : workers) {
            for (Later& l : wk.later) {
                all_d.emplace_back(l.module, std::make_unique<Diagnostics>(sources));
                files.push_back({ParseContext{sources, ctx.names, ctx.arena, *all_d.back().second, nullptr, ctx.wasm32}, l.file_id, std::move(l.bodies)});
            }
        }
        parse_deferred_bodies(files);
        std::stable_sort(all_d.begin(), all_d.end(), [](const auto& a, const auto& b) { return a.first < b.first; });
        for (auto& p : all_d) ctx.diags.adopt(std::move(*p.second));
    }

    // 3. Wire every ItemKind::import's `imported` pointer from the manifest's module table.
    std::unordered_map<std::string, Module*> by_mod_name;
    by_mod_name.reserve(n);
    for (std::size_t i = 0; i < n; i++) by_mod_name[manifest.modules[i].module_name] = mods[i];

    for (std::size_t i = 0; i < n; i++) {
        const IncrModule& im = manifest.modules[i];
        std::unordered_map<std::string, Module*> edge_map;
        edge_map.reserve(im.imports.size());
        for (const IncrImportEdge& e : im.imports) {
            if (e.target < n) edge_map[e.path] = mods[e.target];
        }
        for (Item* it : mods[i]->items) {
            if (it->kind != ItemKind::import) continue;
            std::string p = dotted(it->import_path.parts, ctx.names);
            if (auto ei = edge_map.find(p); ei != edge_map.end()) {
                it->imported = ei->second;
            } else if (auto bi = by_mod_name.find(p); bi != by_mod_name.end()) {
                it->imported = bi->second;
            }
        }
    }

    for (Module* m : mods) select_targets(ctx, m);

    // 4. Populate IncrementalCheck and IncrementalEmit inputs.
    out_incr_check.incremental = true;
    for (const auto& [idx, pi] : plan.partial) {
        if (!pi.is_partial) continue;
        out_incr_check.seeded_used_names[mods[idx]] = pi.seeded_used_names;
        out_incr_check.capture_used_refs_for.insert(mods[idx]);
    }
    // A large module that's checked whole needs what its functions use too, or the next edit of one of its
    // bodies would find the others' functions unused.
    for (std::size_t idx : plan.dirty_indices) {
        const Module* m = mods[idx];
        bool is_std = !m->name.parts.empty() && ctx.names.text(m->name.parts[0]) == "std";
        if (!is_std && ctx.sources.file(m->file).text.size() > kLargeModuleBytes) out_incr_check.capture_used_refs_for.insert(m);
    }
    if (out_incr_emit) {
        out_incr_emit->incremental = true;
        for (std::size_t idx : plan.dirty_indices) {
            out_incr_emit->dirty_modules.insert(mods[idx]);
            if (auto pit = plan.partial.find(idx); pit != plan.partial.end() && pit->second.is_partial) {
                out_incr_emit->dirty_shards[mods[idx]] = {manifest.modules[idx].shard_count, pit->second.dirty_shards};
                for (const IncrFnEntry& fe : manifest.modules[idx].fn_entries) out_incr_emit->fn_shards[fe.c_name] = fe.shard_idx;
            } else if (manifest.modules[idx].units.size() == 1 &&
                       manifest.modules[idx].units[0].name.compare(0, 9, "__cx_grp_") == 0) {
                out_incr_emit->mod_groups[mods[idx]] = manifest.modules[idx].units[0].name;
            }
        }
        out_incr_emit->cached_shared_gens = plan.cached_shared_gens;
        out_incr_emit->cached_shared_glue = plan.cached_shared_glue;
        out_incr_emit->cached_embeds = plan.cached_embeds;
        out_incr_emit->external_fns.insert(manifest.external_fn_names.begin(), manifest.external_fn_names.end());
        for (std::size_t i = 0; i < n; i++) {
            if (manifest.modules[i].shard_count > 1) out_incr_emit->sharded_modules.insert(mods[i]);
        }
    }

    out_modules.clear();
    out_modules.reserve(n + 1);
    out_modules.push_back(core_mod);
    for (Module* m : mods) out_modules.push_back(m);
    return true;
}

bool update_incr_manifest(
    IncrManifest& manifest,
    const IncrPlan& plan,
    const Program& prog,
    const Sources& sources,
    const Names& names,
    const std::vector<Module*>& loaded_modules,
    std::int64_t build_start,
    const IncrementalCheck& incr_check,
    const IncrementalEmit* incr_emit,
    const std::vector<CFile>* c_files,
    const BuildResult* build_res,
    std::string_view os_name,
    bool& stubs_changed) {
    stubs_changed = false;
    // Update changed modules' stamps, hashes, stubs, fn_entries, and rebuilt units.
    std::size_t n = manifest.modules.size();
    if (loaded_modules.size() != n + 1) return false;

    // Group newly compiled dirty units by owner tag.
    std::unordered_map<std::string, std::vector<IncrUnit>> new_units_by_prefix;
    if (!manifest.check_only && incr_emit && c_files && build_res &&
        c_files->size() == build_res->units.size() &&
        c_files->size() == incr_emit->out_unit_owner.size()) {
        for (std::size_t i = 0; i < c_files->size(); i++) {
            const std::string& owner = incr_emit->out_unit_owner[i];
            IncrUnit u{(*c_files)[i].name, build_res->units[i].obj_path,
                       build_res->units[i].content_hash, build_res->units[i].rt_mask};
            if (owner == "__inc_gen__" || owner == "__inc_glue__" || owner == "__gen__" || owner == "__glue__") {
                manifest.shared_units.push_back(std::move(u));
            } else if (owner == "__embed__") {
                auto ei = incr_emit->out_embed_consts.find((*c_files)[i].name);
                if (ei != incr_emit->out_embed_consts.end()) {
                    manifest.embed_units.emplace_back(ei->second, std::move(u));
                }
            } else if (owner.compare(0, 6, "__grp_") == 0) {
                auto gi = incr_emit->out_group_members.find(owner);
                if (gi != incr_emit->out_group_members.end()) {
                    for (const std::string& mp : gi->second) new_units_by_prefix[mp].push_back(u);
                }
            } else {
                new_units_by_prefix[owner].push_back(std::move(u));
            }
        }
        for (const std::string& gn : incr_emit->out_shared_gens) manifest.shared_gen_names.push_back(gn);
        for (const std::string& gl : incr_emit->out_shared_glue) manifest.shared_glue_names.push_back(gl);
        for (const std::string& fn : incr_emit->out_external_fns) manifest.external_fn_names.push_back(fn);
    }

    for (std::size_t idx : plan.dirty_indices) {
        IncrModule& im = manifest.modules[idx];
        Module* mod = loaded_modules[idx + 1];
        bool local_decl_changed = false;
        if (auto ch = plan.changed_hashes.find(idx); ch != plan.changed_hashes.end()) {
            im.content_hash = ch->second;
            im.stamp = safe_stamp(im.abs_path, build_start);
        }
        if (auto ph = plan.new_pub_hashes.find(idx); ph != plan.new_pub_hashes.end()) {
            im.pub_interface_hash = ph->second;
        }
        if (auto lh = plan.new_local_hashes.find(idx); lh != plan.new_local_hashes.end()) {
            if (lh->second != im.local_decl_hash) local_decl_changed = true;
            im.local_decl_hash = lh->second;
        }
        if (local_decl_changed) {
            if (auto st = plan.new_stub_texts.find(idx); st != plan.new_stub_texts.end()) {
                im.stub_offset = static_cast<std::uint32_t>(manifest.stubs_blob.size());
                im.stub_len = static_cast<std::uint32_t>(st->second.size());
                manifest.stubs_blob.append(st->second);
                stubs_changed = true;
            }
        }
        // Update fn_entries for large dirty modules.
        if (auto pit = plan.partial.find(idx); pit != plan.partial.end() && pit->second.is_partial) {
            im.fn_entries = pit->second.updated_fn_entries;
            for (std::size_t k = 0; k < im.fn_entries.size(); k++) {
                if (!pit->second.dirty_fn_positions.count(k)) continue;
                IncrFnEntry& fe = im.fn_entries[k];
                if (auto ur = incr_check.fn_used_refs.find(fe.c_name); ur != incr_check.fn_used_refs.end()) {
                    fe.used_refs = ur->second;
                }
            }
            // Replace only the rebuilt shards in im.units.
            if (auto nu = new_units_by_prefix.find(im.prefix); nu != new_units_by_prefix.end()) {
                for (const IncrUnit& u : nu->second) {
                    bool replaced = false;
                    for (IncrUnit& old_u : im.units) {
                        if (old_u.name == u.name) {
                            old_u = u;
                            replaced = true;
                            break;
                        }
                    }
                    if (!replaced) im.units.push_back(u);
                }
            }
        } else {
            // Whole module was rebuilt.
            if (auto nu = new_units_by_prefix.find(im.prefix); nu != new_units_by_prefix.end()) {
                im.units = std::move(nu->second);
            }
            if (incr_emit) {
                if (auto si = incr_emit->out_mod_shards.find(im.prefix); si != incr_emit->out_mod_shards.end()) {
                    im.shard_count = static_cast<std::uint32_t>(si->second);
                }
            }
            const SourceFile& sf = sources.file(mod->file);
            bool is_std = !mod->name.parts.empty() && names.text(mod->name.parts[0]) == "std";
            im.fn_entries.clear();  // also of a module that's no longer large, whose functions these were
            if (!is_std && sf.text.size() > kLargeModuleBytes) {
                std::vector<SkippedBody> skipped = collect_non_generic_bodies(mod);
                im.fn_entries.reserve(skipped.size());
                for (const SkippedBody& b : skipped) {
                    IncrFnEntry fe;
                    fe.fn_name = b.fn->name ? std::string(names.text(b.fn->name)) : std::string();
                    fe.c_name = std::string(b.fn->c_name);
                    fe.start_line = sf.position(b.begin).first;
                    fe.body_hash = hash_hex({std::string_view(sf.text).substr(b.begin, b.end - b.begin)});
                    if (incr_emit && im.shard_count > 1) {
                        if (auto fs = incr_emit->out_fn_shards.find(fe.c_name); fs != incr_emit->out_fn_shards.end()) {
                            fe.shard_idx = static_cast<std::uint32_t>(fs->second);
                        }
                    }
                    if (auto ur = incr_check.fn_used_refs.find(fe.c_name); ur != incr_check.fn_used_refs.end()) {
                        fe.used_refs = ur->second;
                    }
                    im.fn_entries.push_back(std::move(fe));
                }
            }
        }
        // Update linked libs/frameworks for dirty modules (skip for partial modules to preserve skipped fns' links).
        if (!plan.partial.count(idx)) {
            im.linked_libs.clear();
            im.linked_frameworks.clear();
            for (const Program::Link& l : prog.links) {
                if (l.item->module != mod) continue;
                if (!l.os.empty() && l.os != os_name) continue;
                if (l.framework && os_name != "macos" && os_name != "ios") continue;
                bool called = l.item->used;
                for (const Item* mem : l.item->members) called = called || mem->used;
                if (!called) continue;
                auto& dst = l.framework ? im.linked_frameworks : im.linked_libs;
                std::string nm(l.name);
                if (std::find(dst.begin(), dst.end(), nm) == dst.end()) dst.push_back(std::move(nm));
            }
        }
    }
    for (IncrWatchedFile& wd : manifest.watched_folders) {
        wd.stamp = stamp_of(wd.path);
    }
    manifest.tests.clear();
    for (const Item* t : prog.tests) manifest.tests.emplace_back(names.text(t->name));
    return true;
}

}  // namespace calx
