#include "index.h"

#include <algorithm>
#include <cctype>
#include <cstdlib>
#include <memory>
#include <unordered_set>

#include "ast.h"
#include "builtins.h"
#include "contracts.h"
#include "effects.h"
#include "expand.h"
#include "modules.h"
#include "toolchain.h"

namespace calx {

namespace {

bool word_char(char c) { return std::isalnum(static_cast<unsigned char>(c)) || c == '_'; }

// `s` on one line, with one space wherever it had any whitespace.
std::string one_line(std::string_view s) {
    std::string out;
    for (char c : s) {
        if (c == ' ' || c == '\t' || c == '\n' || c == '\r') {
            if (!out.empty() && out.back() != ' ') out += ' ';
        } else {
            out += c;
        }
    }
    while (!out.empty() && out.back() == ' ') out.pop_back();
    // `f(\n    a: i32,\n)` reads better as `f(a: i32)`.
    std::string tidy;
    for (std::size_t i = 0; i < out.size(); i++) {
        if (out[i] == ' ' && !tidy.empty() && tidy.back() == '(') continue;
        if (out[i] == ' ' && i + 1 < out.size() && out[i + 1] == ')') {
            if (!tidy.empty() && tidy.back() == ',') tidy.pop_back();
            continue;
        }
        tidy += out[i];
    }
    return tidy;
}

// `s`, which starts partway along a line, with the indentation its other lines share taken off.
std::string dedent(std::string_view s) {
    std::size_t least = std::string_view::npos;
    for (std::size_t i = s.find('\n'); i != std::string_view::npos; i = s.find('\n', i + 1)) {
        std::size_t j = i + 1;
        while (j < s.size() && s[j] == ' ') j++;
        if (j < s.size() && s[j] != '\n' && s[j] != '\r') least = std::min(least, j - i - 1);
    }
    std::string out;
    for (std::size_t i = 0; i < s.size(); i++) {
        if (s[i] == '\r') continue;
        out += s[i];
        if (s[i] != '\n' || least == std::string_view::npos) continue;
        for (std::size_t k = 0; k < least && i + 1 < s.size() && s[i + 1] == ' '; k++) i++;
    }
    return out;
}

// A program read and checked for an editor: `calx check`'s work, except that a file with syntax
// errors is checked too, without what they're in, so an unfinished line doesn't take away what's
// known about the rest.
struct Checked {
    Sources sources;
    Diagnostics diags{sources};
    Names names;
    Arena arena;
    Types types{arena};
    std::string home_error;
    std::string home = find_home(home_error);
    std::unique_ptr<ModuleLoader> loader;
    Program program;
    Completion completion;
    std::uint32_t file = 0;
    Module* main = nullptr;
    // How many of `diags` `calx check` would give: the rest came of checking a program that has
    // syntax errors or a missing module.
    std::size_t shown = 0;

    explicit Checked(const IndexRequest& request) {
        sources.use_open(request.open);
        file = sources.add(request.path, request.text);
        ParseContext pc{sources, names, arena, diags};
        loader = std::make_unique<ModuleLoader>(pc, sources, home, home_error);
        PackageOptions po;
        po.enabled = true;
        loader->use_packages(po);
        loader->load(file);
        bool whole = !diags.has_errors();
        if (whole) {
            ExpandOptions xo;
            xo.home = home;
            xo.home_error = home_error;
            xo.seconds = 10;
            whole = expand_attributes(pc, sources, *loader, xo) && !diags.has_errors();
        }
        shown = diags.all().size();
        const std::vector<Module*>& modules = loader->modules();
        for (Module* m : modules) {
            if (m && m->file == file) main = m;
        }
        if (!main || modules.back() != main) {
            main = nullptr;
            return;
        }
        CheckOptions co;
        co.need_main = false;
        if (loader->packages().any()) co.allow_unsafe_modules = loader->packages().packages[0].allow_unsafe_modules;
        if (!request.marker.empty()) {
            completion.marker = names.intern(request.marker);
            co.completion = &completion;
        }
        check_program(CheckContext{sources, names, arena, diags, types}, modules, program, co);
        if (whole && !diags.has_errors() && request.marker.empty()) {
            // What functions say they do, or don't: `@effects`, `@no_alloc` and the like.
            check_effects(program, sources, names, EmitOptions{}, diags);
            if (!diags.has_errors()) check_contracts(program, sources, names, EmitOptions{}, diags);
        }
        if (whole) shown = diags.all().size();
    }

    std::string_view text(Name n) const { return names.text(n); }

    std::string module_name(const Module* m) const {
        std::string out;
        for (Name n : m->name.parts) out += (out.empty() ? "" : ".") + std::string(text(n));
        return out;
    }

    // The span code an attribute generated came from, and any other span as it is.
    Span written(Span s) const {
        while (s.file != 0 && sources.file(s.file).generated_at.file != 0) s = sources.file(s.file).generated_at;
        return s;
    }

    TextRange range(Span s) const {
        const SourceFile& f = sources.file(s.file);
        auto [l0, c0] = f.editor_position(s.begin);
        auto [l1, c1] = f.editor_position(s.end);
        return {{l0, c0}, {l1, c1}};
    }

    Place place(Span s) const {
        s = written(s);
        if (s.file == 0 || sources.file(s.file).path == "<std.core>") return {};
        return {sources.file(s.file).path, range(s)};
    }

    std::string_view source(Span s) const {
        if (s.file == 0) return {};
        std::string_view all = sources.file(s.file).text;
        return s.begin >= all.size() || s.end <= s.begin ? std::string_view{} : all.substr(s.begin, s.end - s.begin);
    }

    // Where the word `name` first is in `s`, or an empty span.
    Span find(Span s, std::string_view name) const {
        std::string_view in = source(s);
        // `Fn(i32) -> bool` is a type parameter of its own, whose name is all of that.
        if (!std::all_of(name.begin(), name.end(), word_char)) return {};
        for (std::size_t i = in.find(name); i != std::string_view::npos && !name.empty(); i = in.find(name, i + 1)) {
            if (i > 0 && word_char(in[i - 1])) continue;
            if (i + name.size() < in.size() && word_char(in[i + name.size()])) continue;
            auto at = s.begin + static_cast<std::uint32_t>(i);
            return {s.file, at, at + static_cast<std::uint32_t>(name.size())};
        }
        return {};
    }

    // The same, the last place it is.
    Span find_last(Span s, std::string_view name) const {
        Span last;
        for (Span rest = s;;) {
            Span at = find(rest, name);
            if (at.file == 0) return last;
            last = at;
            rest.begin = at.end;
        }
    }

    // How an item is declared, without a function's body or an attribute's line.
    std::string declaration(const Item* it) const {
        if (it->origin) it = it->origin;
        Span s = it->span;
        if (s.file == 0) return {};
        // The span can start with attributes, each on a line of its own.
        if (it->name_span.file == s.file && it->name_span.begin >= s.begin) {
            std::string_view all = sources.file(s.file).text;
            std::uint32_t line = it->name_span.begin;
            while (line > s.begin && all[line - 1] != '\n') line--;
            s.begin = line;
            while (s.begin < it->name_span.begin && (all[s.begin] == ' ' || all[s.begin] == '\t')) s.begin++;
        }
        if (it->kind == ItemKind::fn) {
            if (it->body && it->body->span.file == s.file) s.end = std::max(s.begin, it->body->span.begin);
            std::string out = one_line(source(s));
            if (out.size() > 90) return dedent(source(s));
            return out;
        }
        std::string_view all = source(s);
        while (!all.empty() && std::isspace(static_cast<unsigned char>(all.back()))) all.remove_suffix(1);
        if (std::count(all.begin(), all.end(), '\n') > 24 || all.size() > 2000) {
            std::size_t end = it->kind == ItemKind::const_ ? all.find('=') : all.find('{');
            return one_line(all.substr(0, end)) + (it->kind == ItemKind::const_ ? "= ..." : "{ ... }");
        }
        return dedent(all);
    }
};

NamedKind kind_of(const Item* it) {
    switch (it->kind) {
        case ItemKind::struct_: return NamedKind::struct_;
        case ItemKind::enum_: return NamedKind::enum_;
        case ItemKind::interface: return NamedKind::interface;
        case ItemKind::type_alias: return NamedKind::alias;
        case ItemKind::const_: return NamedKind::constant;
        default: return it->is_method ? NamedKind::method : NamedKind::function;
    }
}

// Goes over the main module's syntax tree once it's checked, and notes what each name is.
class Indexer {
public:
    Indexer(const Checked& c, Index& out) : c_(c), out_(out) {}

    void run() {
        const Module* m = c_.main;
        std::string_view all = c_.sources.file(c_.file).text;
        for (Item* it : m->items) {
            if (it->kind == ItemKind::import) import(it);
            else if (it->name) items_.emplace(it->name, it);
        }
        for (Item* it : m->items) {
            if (it->span.file == c_.file) item(it, out_.outline);
        }
        // Generated code and what the checker rewrote can note a place twice, or one that isn't
        // where the name is written.
        std::erase_if(out_.uses, [&](const NameUse& u) {
            if (u.end > all.size() || u.begin >= u.end) return true;
            std::string_view s = all.substr(u.begin, u.end - u.begin);
            return !std::all_of(s.begin(), s.end(), [](char c) { return word_char(c) || c == '.'; });
        });
        std::stable_sort(out_.uses.begin(), out_.uses.end(), [](const NameUse& a, const NameUse& b) {
            return a.begin != b.begin ? a.begin < b.begin : a.shorthand > b.shorthand;
        });
        auto same = [](const NameUse& a, const NameUse& b) { return a.begin == b.begin && a.shorthand == b.shorthand; };
        out_.uses.erase(std::unique(out_.uses.begin(), out_.uses.end(), same), out_.uses.end());
        std::sort(out_.hints.begin(), out_.hints.end(), [](const TypeHint& a, const TypeHint& b) { return a.at < b.at; });
        auto same_hint = [](const TypeHint& a, const TypeHint& b) { return a.at == b.at; };
        out_.hints.erase(std::unique(out_.hints.begin(), out_.hints.end(), same_hint), out_.hints.end());
    }

private:
    static constexpr std::uint32_t kNone = 0xFFFFFFFFu;

    // --- what names stand for ----------------------------------------------------------------

    std::uint32_t add(const void* key, Named n) {
        auto id = static_cast<std::uint32_t>(out_.named.size());
        out_.named.push_back(std::move(n));
        if (key) ids_.emplace(key, id);
        return id;
    }

    void place(Named& n, Span decl, std::string_view name) const {
        Span at = c_.find(decl, name);
        n.at = c_.place(at.file ? at : decl);
        if (n.at.path.empty()) n.fixed = "it's built into Calx";
        else if (decl.file != 0 && c_.sources.file(decl.file).generated_at.file != 0) n.fixed = "an attribute generated it";
    }

    std::uint32_t named(const Item* it) {
        if (!it) return kNone;
        if (it->origin) it = it->origin;
        if (it->is_closure || !it->name) return kNone;
        if (auto f = ids_.find(it); f != ids_.end()) return f->second;
        Named n{kind_of(it), std::string(c_.text(it->name)), c_.declaration(it), {}, std::string(it->doc), {}, nullptr, false};
        if (it->module && it->module != c_.main) n.where = c_.module_name(it->module);
        place(n, it->name_span, n.name);
        n.local = it->module == c_.main && !it->is_pub && !it->interface_item && it->kind != ItemKind::interface;
        if (!n.fixed && it->interface_item) n.fixed = kAgreed;
        if (!n.fixed && n.name == "main") n.fixed = "a program starts at `main`";
        if (!n.fixed && is_symbol(it)) n.fixed = "code outside Calx has it by that name";
        return add(it, std::move(n));
    }

    static constexpr const char* kAgreed = "an interface and each type that implements it have to agree on it";

    // Whether a function's name is also the one a linker has for it, which no attribute gives.
    bool is_symbol(const Item* it) const {
        if (it->is_extern) return it->link_name.empty();
        if (it->exported) return true;
        if (!it->export_c) return false;
        for (const Attribute& a : it->attributes) {
            if (c_.text(a.name.parts[0]) != "export_c") continue;
            for (const Arg& g : a.args) {
                if (!g.name) return false;
            }
        }
        return true;
    }

    std::uint32_t named(const Module* m) {
        if (!m) return kNone;
        if (auto f = ids_.find(m); f != ids_.end()) return f->second;
        std::string name = c_.module_name(m);
        Named n{NamedKind::module, name.substr(name.rfind('.') + 1), "module " + name, {}, std::string(m->doc), {}, nullptr, false};
        n.fixed = "a module is named by its file";
        if (!m->builtin && m->file) n.at = {c_.sources.file(m->file).path, {}};
        return add(m, std::move(n));
    }

    std::uint32_t named(const Local* l) {
        if (!l) return kNone;
        if (auto f = ids_.find(l); f != ids_.end()) return f->second;
        std::string name(c_.text(l->name));
        if (name.empty() || (!word_char(name[0]))) return kNone;
        std::string type = l->type ? std::string(l->type->name) : std::string();
        const char* mode = l->mode == ParamMode::mut ? "mut " : l->mode == ParamMode::own ? "own " : "";
        std::string code = l->is_param       ? name + ": " + mode + type
                           : l->is_loop_var  ? "for " + std::string(mode) + name + ": " + type
                           : l->is_part_view ? "mut " + name + ": " + type
                                             : (l->is_var ? "var " : "let ") + name + ": " + type;
        Named n{l->is_param ? NamedKind::parameter : NamedKind::variable, name, code, {}, {}, {}, nullptr, true};
        place(n, l->span, name);
        if (name == "self") n.fixed = "`self` is a keyword";
        return add(l, std::move(n));
    }

    // Field `i` of a struct, or of a variant of an enum that has named ones.
    std::uint32_t named_field(const Item* of, const Slice<FieldDecl>& fields, std::uint32_t i, const std::string& holder) {
        if (i >= fields.size() || !fields[i].name) return kNone;
        const FieldDecl& f = fields[i];
        if (auto found = ids_.find(&f); found != ids_.end()) return found->second;
        std::string name(c_.text(f.name));
        std::string code = (f.is_pub ? "pub " : "") + name + ": " + (f.type ? one_line(c_.source(f.type->span)) : std::string());
        Named n{NamedKind::field, name, code, holder, std::string(f.doc), {}, nullptr, false};
        place(n, f.span, name);
        n.local = of->module == c_.main && !of->is_pub;
        return add(&f, std::move(n));
    }

    std::uint32_t named_field(const Type* t, std::uint32_t i) {
        if (!t || t->kind != TypeKind::struct_) return kNone;
        const Item* s = t->generic ? t->generic : t->item;
        return named_field(s, s->fields, i, std::string(c_.text(s->name)));
    }

    std::uint32_t named_variant(const Type* t, std::uint32_t i) {
        if (!t || t->kind != TypeKind::enum_ || t->is_result) return kNone;
        const Item* e = t->generic ? t->generic : t->item;
        if (!e || i >= e->variants.size()) return kNone;
        const VariantDecl& v = e->variants[i];
        if (auto found = ids_.find(&v); found != ids_.end()) return found->second;
        Named n{NamedKind::variant, std::string(c_.text(v.name)), {}, std::string(c_.text(e->name)), std::string(v.doc), {}, nullptr, false};
        n.code = n.where + "." + one_line(c_.source(v.span));
        place(n, v.span, n.name);
        n.local = e->module == c_.main && !e->is_pub;
        return add(&v, std::move(n));
    }

    std::uint32_t named_parameter(const GenericParam& g) {
        if (auto found = ids_.find(&g); found != ids_.end()) return found->second;
        Named n{NamedKind::type_parameter, std::string(c_.text(g.name)), one_line(c_.source(g.span)), {}, {}, {}, nullptr, true};
        place(n, g.span, n.name);
        return add(&g, std::move(n));
    }

    std::uint32_t named_builtin(NamedKind kind, std::string_view name, std::string code, std::string_view doc) {
        std::string key = std::to_string(static_cast<int>(kind)) + code;
        auto [it, fresh] = builtin_ids_.emplace(std::move(key), kNone);
        if (fresh) {
            it->second = add(nullptr, Named{kind, std::string(name), std::move(code), {}, std::string(doc), {}, "it's built into Calx", false});
        }
        return it->second;
    }

    // A method or a constant the compiler has for a type: `push` of a `List<i32>`.
    std::uint32_t named_member(const Type* t, Name member, bool on_type) {
        if (!t) return kNone;
        std::string_view name = c_.text(member);
        for (const BuiltinName& b : builtin_members(t, on_type)) {
            if (b.name != name) continue;
            std::string code = builtin_signature(b.signature, t);
            bool fn = b.signature.find('(') != std::string_view::npos;
            return named_builtin(fn ? NamedKind::method : NamedKind::constant, name, std::string(t->name) + "." + code, b.doc);
        }
        return kNone;
    }

    std::uint32_t named_builtin(std::string_view name) {
        for (const BuiltinName& b : builtin_functions()) {
            if (b.name == name) return named_builtin(NamedKind::builtin_function, name, "fn " + std::string(b.signature), b.doc);
        }
        for (const BuiltinName& b : builtin_types()) {
            if (b.name == name) return named_builtin(NamedKind::builtin_type, name, std::string(name), b.doc);
        }
        return kNone;
    }

    // --- where they're written ---------------------------------------------------------------

    void use(Span at, std::uint32_t id, bool declares = false, bool shorthand = false) {
        if (id == kNone || at.file != c_.file) return;
        out_.uses.push_back({at.begin, at.end, id, declares, shorthand});
    }

    // Notes `name` where it's first written in `s`, if it is.
    void use_in(Span s, Name name, std::uint32_t id, bool declares = false) {
        if (id != kNone && s.file == c_.file && name) use(c_.find(s, c_.text(name)), id, declares);
    }

    // A path as written, `fs.Kind.Dir` or `Kind.Dir`, whose names the checker may have joined:
    // its parts, each with its place.
    std::vector<std::pair<std::string_view, Span>> words(Span s) const {
        std::vector<std::pair<std::string_view, Span>> out;
        std::string_view in = c_.source(s);
        for (std::size_t i = 0; i < in.size();) {
            if (!word_char(in[i])) {
                if (in[i] != '.' && !std::isspace(static_cast<unsigned char>(in[i]))) break;
                i++;
                continue;
            }
            std::size_t j = i;
            while (j < in.size() && word_char(in[j])) j++;
            auto at = s.begin + static_cast<std::uint32_t>(i);
            out.push_back({in.substr(i, j - i), Span{s.file, at, at + static_cast<std::uint32_t>(j - i)}});
            i = j;
        }
        return out;
    }

    const Item* item_named(std::string_view name) const {
        for (const auto* names : {&items_, &imports_}) {
            for (const auto& [n, it] : *names) {
                if (c_.text(n) == name) return it;
            }
        }
        // `Display`, `Order` and the others every module has.
        for (const Module* m : c_.loader->modules()) {
            if (m->builtin) return item_in(m, name);
        }
        return nullptr;
    }

    const Item* item_in(const Module* m, std::string_view name) const {
        for (const Item* it : m->items) {
            if (it->kind != ItemKind::import && it->name && c_.text(it->name) == name) return it;
        }
        return nullptr;
    }

    const Module* module_named(std::string_view name) const {
        for (const auto& [n, m] : modules_) {
            if (c_.text(n) == name) return m;
        }
        return nullptr;
    }

    // A path that starts with an item: notes it, with the module before it, and gives how many of
    // its words that was.
    std::size_t path_start(const std::vector<std::pair<std::string_view, Span>>& path, const Item** found = nullptr) {
        if (path.empty()) return 0;
        for (auto g = generics_.rbegin(); g != generics_.rend(); ++g) {
            for (const GenericParam& p : **g) {
                if (c_.text(p.name) != path[0].first) continue;
                use(path[0].second, named_parameter(p));
                return 1;
            }
        }
        if (path.size() > 1) {
            if (const Module* m = module_named(path[0].first)) {
                use(path[0].second, named(m));
                if (const Item* it = item_in(m, path[1].first)) {
                    use(path[1].second, named(it));
                    if (found) *found = it;
                }
                return 2;
            }
        }
        if (const Item* it = item_named(path[0].first)) {
            use(path[0].second, named(it));
            if (found) *found = it;
            return 1;
        }
        use(path[0].second, named_builtin(path[0].first));
        return 1;
    }

    // --- the tree ----------------------------------------------------------------------------

    void import(const Item* it) {
        const Module* m = it->imported;
        if (!m) return;
        auto path = words(it->import_path.span);
        if (!path.empty()) use(Span{c_.file, path.front().second.begin, path.back().second.end}, named(m));
        if (it->import_names.empty()) {
            Name last = it->import_alias ? it->import_alias : it->import_path.parts[it->import_path.parts.size() - 1];
            modules_.emplace(last, m);
            if (it->import_alias) use(it->import_alias_span, named(m));
        }
        for (const ImportName& n : it->import_names) {
            const Item* found = item_in(m, c_.text(n.name));
            if (!found) continue;
            imports_.emplace(n.alias ? n.alias : n.name, found);
            // An import an attribute generated has no place in the file.
            if (c_.source(n.span) != c_.text(n.name)) continue;
            use(n.span, named(found));
            if (n.alias) use(n.alias_span, named(found));
        }
    }

    void item(const Item* it, std::vector<OutlineItem>& outline) {
        for (const Attribute& a : it->attributes) attribute(a);
        if (it->kind == ItemKind::import) return;
        generics_.push_back(&it->generics);
        for (const GenericParam& g : it->generics) {
            use_in(g.span, g.name, named_parameter(g), true);
            for (TypeExpr* b : g.bounds) type(b);
            type(g.const_type);
        }
        OutlineItem o{std::string(c_.text(it->name)), {}, kind_of(it), it->span, it->name_span, {}};
        if (it->name) use(it->name_span, named(it), true);
        for (const Param& p : it->params) {
            param(p, false);
            if (p.local) named_argument(it, p);
        }
        type(it->result);
        type(it->error);
        for (const FieldDecl& f : it->fields) {
            auto i = static_cast<std::uint32_t>(&f - it->fields.data);
            field(it, it->fields, i, o.name);
            if (f.name) o.inside.push_back(outline_field(f));
        }
        for (const VariantDecl& v : it->variants) {
            use_in(v.span, v.name, named_variant(it->declared, static_cast<std::uint32_t>(&v - it->variants.data)), true);
            for (TypeExpr* t : v.payload) type(t);
            for (const FieldDecl& f : v.fields) {
                field(it, v.fields, static_cast<std::uint32_t>(&f - v.fields.data), o.name + "." + std::string(c_.text(v.name)));
            }
            expr(v.value);
            OutlineItem x{std::string(c_.text(v.name)), {}, NamedKind::variant, v.span, c_.find(v.span, c_.text(v.name)), {}};
            o.inside.push_back(std::move(x));
        }
        type(it->repr);
        type(it->interface);
        type(it->self_type);
        type(it->type);
        expr(it->value);
        for (const Item* m : it->members) {
            if (m->span.file == c_.file) item(m, o.inside);
        }
        block(it->body);
        generics_.pop_back();
        if (it->span.file != c_.file) return;
        if (it->kind == ItemKind::impl && it->self_type) {
            o.name = "impl " + (it->interface ? one_line(c_.source(it->interface->span)) + " for " : std::string()) +
                     one_line(c_.source(it->self_type->span));
            o.kind = NamedKind::struct_;
            o.name_span = it->self_type->span;
        } else if (it->kind == ItemKind::extern_block) {
            o.name = "extern";
            o.kind = NamedKind::module;
            o.name_span = Span{it->span.file, it->span.begin, it->span.begin};
        } else if (it->kind == ItemKind::fn) {
            std::string head = c_.declaration(it);
            std::size_t open = head.find('(');
            if (open != std::string::npos) o.detail = one_line(head.substr(open));
        }
        if (!o.name.empty()) outline.push_back(std::move(o));
    }

    OutlineItem outline_field(const FieldDecl& f) const {
        std::string name(c_.text(f.name));
        return {name, f.type ? one_line(c_.source(f.type->span)) : std::string(), NamedKind::field, f.span, c_.find(f.span, name), {}};
    }

    void field(const Item* of, const Slice<FieldDecl>& fields, std::uint32_t i, const std::string& holder) {
        const FieldDecl& f = fields[i];
        for (const Attribute& a : f.attributes) attribute(a);
        use_in(f.span, f.name, named_field(of, fields, i, holder), true);
        type(f.type);
        expr(f.default_value);
    }

    void attribute(const Attribute& a) {
        if (a.name.span.file == c_.file) {
            const Item* it = nullptr;
            auto path = words(a.name.span);
            if (!path.empty()) {
                it = item_named(path.back().first);
                if (path.size() > 1) {
                    if (const Module* m = module_named(path[0].first)) {
                        use(path[0].second, named(m));
                        it = item_in(m, path.back().first);
                    }
                }
                if (it) use(path.back().second, named(it));
            }
        }
        for (const Arg& g : a.args) expr(g.value);
    }

    void param(const Param& p, bool hint) {
        if (p.local) {
            use_in(p.span, p.name, named(p.local), true);
            if (hint && !p.type) type_hint(c_.find(p.span, c_.text(p.name)), p.local->type);
        }
        type(p.type);
        expr(p.default_value);
    }

    void type_hint(Span name, const Type* t) {
        if (name.file != c_.file || !t || t->kind == TypeKind::error || t->kind == TypeKind::closure || t->is_result) return;
        out_.hints.push_back({name.end, std::string(t->name)});
    }

    void type(const TypeExpr* t) {
        if (!t) return;
        if (t->kind == TypeExprKind::named) {
            auto path = words(t->path.span);
            path_start(path);
        }
        for (const TypeExpr* a : t->args) type(a);
        type(t->inner);
        type(t->error);
        expr(t->length);
    }

    void block(const Block* b) {
        if (!b || !seen_.insert(b).second) return;
        for (const Stmt* s : b->stmts) stmt(s);
        expr(b->tail);
    }

    // Whether `let x = e` shows its type already, as `Point { ... }`, `"text"` and `u8(3)` do.
    static bool says_type(const Expr* e) {
        switch (e->kind) {
            case ExprKind::struct_lit: case ExprKind::string_lit: case ExprKind::bool_lit: case ExprKind::char_lit: return true;
            case ExprKind::call:
                return e->call == CallKind::convert || e->call == CallKind::construct || e->call == CallKind::variant;
            case ExprKind::field: return e->ref == Ref::variant;
            default: return false;
        }
    }

    void stmt(const Stmt* s) {
        bool hint = (s->kind == StmtKind::let && !s->type && s->value && !says_type(s->value)) || s->kind == StmtKind::for_;
        pattern(s->pattern, hint);
        if (s->local && s->pattern) {
            use_in(s->pattern->span, s->local->name, named(s->local), true);
            if (hint) type_hint(c_.find(s->pattern->span, c_.text(s->local->name)), s->local->type);
        }
        type(s->type);
        // What a loop goes over as written comes first: the checker takes `.enumerate()` off `value`.
        for (const Expr* e : {s->written, s->value, s->target, s->else_, s->cond, s->pool, s->step, s->zip_with, s->range_of, s->text_sep}) {
            expr(e);
        }
        block(s->else_block);
        block(s->body);
        if (s->item) item(s->item, inner_);
    }

    void pattern(const Pattern* p, bool hint = false) {
        if (!p) return;
        if (p->local) {
            use_in(p->span, p->local->name, named(p->local), true);
            if (hint) type_hint(c_.find(p->span, c_.text(p->local->name)), p->local->type);
        }
        if (p->kind == PatternKind::variant && p->type && p->type->kind == TypeKind::enum_) {
            Span at = p->path.span.file ? p->path.span : p->span;
            auto path = words(at);
            if (path.size() > 1) path_start({path.begin(), path.end() - 1});
            const Item* e = p->type->generic ? p->type->generic : p->type->item;
            if (!path.empty() && e && p->variant < e->variants.size() && path.back().first == c_.text(e->variants[p->variant].name)) {
                use(path.back().second, named_variant(p->type, p->variant));
            }
        }
        if (p->kind == PatternKind::record && p->type) {
            path_start(words(p->path.span));
            for (const FieldPattern& f : p->fields) {
                std::uint32_t id = kNone;
                if (p->type->kind == TypeKind::struct_) id = named_field(p->type, f.index);
                else if (const VariantDecl* v = variant_of(p)) id = named_field(p->type->generic ? p->type->generic : p->type->item, v->fields, f.index, {});
                Span at = c_.find(f.span, c_.text(f.name));
                bool both = f.pattern && f.pattern->span.begin == at.begin;
                use(at, id, false, both);
            }
        }
        for (const Pattern* e : p->elems) pattern(e, hint);
        for (const FieldPattern& f : p->fields) pattern(f.pattern, false);
        expr(p->value);
        expr(p->end);
    }

    static const VariantDecl* variant_of(const Pattern* p) {
        if (p->type->kind != TypeKind::enum_ || p->type->is_result) return nullptr;
        const Item* e = p->type->generic ? p->type->generic : p->type->item;
        return e && p->variant < e->variants.size() ? &e->variants[p->variant] : nullptr;
    }

    // A name where a value goes, or what's called.
    void name(const Expr* e, const Item* called) {
        Span at = e->path.span.file ? e->path.span : e->span;
        auto path = words(at);
        if (path.empty()) return;
        if (e->local) {
            if (path[0].first == c_.text(e->local->name)) use(path[0].second, named(e->local));
            return;
        }
        const Item* it = called ? called : e->item;
        if (path.size() > 1) {
            path_start(path);
            return;
        }
        if (it && it->name && !it->is_closure && !item_named(path[0].first)) {
            if (path[0].first == c_.text(it->origin ? it->origin->name : it->name)) use(path[0].second, named(it));
            return;
        }
        path_start(path);
    }

    // `a.b`: the name after the `.`, given what `a.b` or a call of it turned out to be.
    void member(const Expr* e, const Expr* call) {
        if (e->is_tuple_index || !e->member) return;
        Span at = c_.find_last(e->span, c_.text(e->member));
        if (at.file == 0) return;
        const Item* it = call && call->item ? call->item : e->item;
        const Type* on = e->lhs ? e->lhs->type : nullptr;
        const Type* of = e->lhs ? e->lhs->named_type : nullptr;
        if (e->kind == ExprKind::optional_field && on) on = on->elem;
        std::uint32_t id = kNone;
        if (e->ref == Ref::variant) id = named_variant(e->type ? e->type : of, e->field_index);
        else if (call && call->call == CallKind::variant) id = named_variant(call->type, call->field_index);
        else if (it && it->name && !it->is_closure) id = named(it);
        else if (of) id = named_member(of, e->member, true);
        else if (call && call->call != CallKind::none && call->call != CallKind::value) id = named_member(on, e->member, false);
        else if (on && on->kind == TypeKind::struct_) id = field_named(on, e->member);
        else id = named_member(on, e->member, false);
        use(at, id);
    }

    std::uint32_t field_named(const Type* t, Name n) {
        const Item* s = t->generic ? t->generic : t->item;
        for (std::uint32_t i = 0; i < s->fields.size(); i++) {
            if (s->fields[i].name == n) return named_field(t, i);
        }
        return kNone;
    }

    void expr(const Expr* e) {
        if (!e || !seen_.insert(e).second) return;
        switch (e->kind) {
            case ExprKind::name: name(e, nullptr); break;
            case ExprKind::self:
                if (e->local) use(c_.find(e->span, "self"), named(e->local));
                break;
            case ExprKind::field:
            case ExprKind::optional_field: member(e, nullptr); break;
            case ExprKind::call: call(e); break;
            case ExprKind::struct_lit: literal(e); break;
            case ExprKind::closure:
                for (const Param& p : e->parts->params) param(p, true);
                break;
            default: break;
        }
        for (const TypeExpr* t : e->parts->type_args) type(t);
        pattern(e->parts->let_pattern);
        for (const MatchArm& a : e->parts->arms) pattern(a.pattern);
        each_child(const_cast<Expr*>(e), [&](Expr* x) { expr(x); }, [&](Block* b) { block(b); });
    }

    void call(const Expr* e) {
        const Expr* f = e->callee;
        // What an operator or `a[k]` calls isn't written.
        if (f && !e->from_operator && !e->from_index) {
            if (f->kind == ExprKind::name && seen_.insert(f).second) {
                name(f, e->item);
                for (const TypeExpr* t : f->parts->type_args) type(t);
            } else if ((f->kind == ExprKind::field || f->kind == ExprKind::optional_field) && seen_.insert(f).second) {
                member(f, e);
                for (const TypeExpr* t : f->parts->type_args) type(t);
                expr(f->lhs);
            }
        }
        // `f(width: 3)`: the name is the parameter's.
        const Item* it = e->item && e->item->origin ? e->item->origin : e->item;
        for (const Arg& a : e->args) {
            if (!a.name || !it) continue;
            for (const Param& p : it->params) {
                if (p.name == a.name && p.local) use(c_.find(a.span, c_.text(a.name)), named_argument(it, p));
            }
        }
    }

    // A parameter that calls can name is known outside its file, unlike any other local.
    std::uint32_t named_argument(const Item* fn, const Param& p) {
        std::uint32_t id = named(p.local);
        if (id == kNone) return id;
        Named& n = out_.named[id];
        if (fn->is_pub || fn->interface_item || fn->module != c_.main) n.local = false;
        if (!n.fixed && fn->interface_item) n.fixed = kAgreed;
        return id;
    }

    void literal(const Expr* e) {
        auto path = words(e->parts->type_path.span);
        const Type* t = e->type;
        const VariantDecl* v = nullptr;
        if (t && t->kind == TypeKind::enum_ && path.size() > 1) {
            const Item* en = t->generic ? t->generic : t->item;
            for (std::uint32_t i = 0; en && i < en->variants.size(); i++) {
                if (c_.text(en->variants[i].name) != path.back().first) continue;
                v = &en->variants[i];
                use(path.back().second, named_variant(t, i));
            }
            path.pop_back();
        }
        path_start(path);
        for (const FieldInit& f : e->parts->fields) {
            Span at = c_.find(f.span, c_.text(f.name));
            std::uint32_t id = kNone;
            if (v) {
                for (std::uint32_t i = 0; i < v->fields.size(); i++) {
                    if (v->fields[i].name == f.name) id = named_field(t->generic ? t->generic : t->item, v->fields, i, {});
                }
            } else if (t && t->kind == TypeKind::struct_) {
                id = field_named(t, f.name);
            }
            use(at, id, false, f.value && f.value->kind == ExprKind::name && f.value->span.begin == at.begin);
        }
    }

    const Checked& c_;
    Index& out_;
    std::unordered_map<Name, const Item*> items_, imports_;
    std::unordered_map<Name, const Module*> modules_;
    std::vector<const Slice<GenericParam>*> generics_;
    std::unordered_map<const void*, std::uint32_t> ids_;
    std::unordered_map<std::string, std::uint32_t> builtin_ids_;
    std::unordered_set<const void*> seen_;
    std::vector<OutlineItem> inner_;
};

std::string file_name(const std::string& path) { return path.substr(path.find_last_of("/\\") + 1); }

// The errors `calx check` gives, on the file itself: one in a module it imports is on the import,
// once for each module, since the file can't work until that's mended.
void problems(const Checked& c, Index& out) {
    std::vector<const Diagnostic*> all;
    for (std::size_t i = 0; i < c.shown; i++) all.push_back(&c.diags.all()[i]);
    std::stable_sort(all.begin(), all.end(), [](const Diagnostic* a, const Diagnostic* b) {
        return a->span.file != b->span.file ? a->span.file < b->span.file : a->span.begin < b->span.begin;
    });
    std::unordered_set<std::uint32_t> told;
    for (const Diagnostic* d : all) {
        FileProblem p;
        p.severity = d->severity;
        Span at = c.diags.visible(c.diags.written_at(*d, p.message));
        if (at.file != 0 && at.file != c.file) {
            if (d->severity != Severity::error || !told.insert(at.file).second) continue;
            const SourceFile& f = c.sources.file(at.file);
            auto [line, col] = f.position(at.begin);
            p.notes.push_back({c.place(at), p.message});
            p.message = file_name(f.path) + ":" + std::to_string(line) + ":" + std::to_string(col) + ": " + p.message;
            at = Span{c.file, 0, 0};
            if (c.main) {
                for (const Item* it : c.main->items) {
                    if (it->kind == ItemKind::import && it->imported && it->imported->file == d->span.file) at = it->import_path.span;
                }
            }
            at = c.diags.visible(at);
        }
        if (at.file) p.range = c.range(at);
        for (const auto& [span, message] : d->notes) {
            if (span.file) p.notes.push_back({c.place(c.diags.visible(span)), message});
        }
        out.problems.push_back(std::move(p));
    }
}

bool takes_arguments(const Item* it) {
    for (const Param& p : it->params) {
        if (!p.is_self) return true;
    }
    return false;
}

Suggestion suggestion(const Checked& c, const Candidate& x) {
    Suggestion s;
    s.kind = x.kind;
    s.name = x.name;
    s.detail = x.detail;
    s.doc = std::string(x.doc);
    s.called = x.kind == Candidate::Kind::function || x.kind == Candidate::Kind::method;
    s.imported = x.item && x.item->module && x.item->module != c.main;
    if (x.item && x.kind != Candidate::Kind::variant) {
        s.builtin = x.item->span.file && c.sources.file(x.item->span.file).path == "<std.core>";
        s.takes = takes_arguments(x.item);
        if (s.detail.empty()) s.detail = one_line(c.declaration(x.item));
        if (s.detail.size() > 300) s.detail = s.detail.substr(0, 297) + "...";
    }
    return s;
}

}  // namespace

const NameUse* Index::at(std::uint32_t offset) const {
    // The first that ends at or after it, since the cursor can be just past a name.
    auto it = std::lower_bound(uses.begin(), uses.end(), offset, [](const NameUse& u, std::uint32_t o) { return u.end < o; });
    // Between two names that touch nothing is written, so the one the cursor is in comes first.
    const NameUse* best = nullptr;
    for (; it != uses.end() && it->begin <= offset; ++it) {
        if (!best || it->begin == best->begin || (offset < it->end && offset >= best->end)) best = &*it;
    }
    return best;
}

Index index_file(const IndexRequest& request) {
    Index out;
    Checked c(request);
    if (c.main) Indexer(c, out).run();
    problems(c, out);
    out.root = c.loader->root();
    for (std::uint32_t i = 1; i <= c.sources.count(); i++) {
        out.size += c.sources.file(i).text.size();
        if (i != c.file) out.files.push_back(Sources::open_key(c.sources.file(i).path));
    }
    return out;
}

std::size_t syntax_errors(const std::string& path, const std::string& text) {
    Sources sources;
    Diagnostics diags(sources);
    Names names;
    Arena arena;
    parse_file(ParseContext{sources, names, arena, diags}, sources.add(path, text));
    return diags.error_count();
}

Suggestions suggest(const IndexRequest& request) {
    Checked c(request);
    Suggestions out;
    out.place = c.completion.place;
    for (const Candidate& x : c.completion.found) out.list.push_back(suggestion(c, x));
    auto built_in = [&](const Type* t, bool on_type) {
        if (!t) return;
        for (const BuiltinName& b : builtin_members(t, on_type)) {
            bool there = std::any_of(out.list.begin(), out.list.end(), [&](const Suggestion& s) { return s.name == b.name; });
            if (there) continue;
            std::string signature = builtin_signature(b.signature, t);
            Suggestion s;
            s.name = std::string(b.name);
            s.called = signature.find('(') == b.name.size() || signature.find('<') == b.name.size();
            s.kind = !s.called ? Candidate::Kind::constant : on_type ? Candidate::Kind::function : Candidate::Kind::method;
            s.takes = s.called && signature.find("()") == std::string::npos;
            s.detail = (s.called ? "fn " : "") + signature;
            s.doc = std::string(b.doc);
            s.builtin = true;
            out.list.push_back(std::move(s));
        }
    };
    built_in(c.completion.on, false);
    built_in(c.completion.named, true);
    return out;
}

std::vector<Suggestion> module_names(const IndexRequest& request, const std::string& path) {
    // A program that only imports it, in the file's own place, finds it as the file would.
    IndexRequest r = request;
    r.marker.clear();
    r.text = "import " + path + "\n";
    std::vector<Suggestion> out;
    Checked c(r);
    if (!c.main) return out;
    for (const Item* it : c.main->items) {
        if (it->kind != ItemKind::import || !it->imported) continue;
        for (const Item* x : it->imported->items) {
            if (!x->is_pub || !x->name || x->kind == ItemKind::import) continue;
            NamedKind k = kind_of(x);
            Candidate y;
            y.kind = k == NamedKind::struct_     ? Candidate::Kind::struct_
                     : k == NamedKind::enum_     ? Candidate::Kind::enum_
                     : k == NamedKind::interface ? Candidate::Kind::interface
                     : k == NamedKind::constant  ? Candidate::Kind::constant
                     : k == NamedKind::alias     ? Candidate::Kind::alias
                                                 : Candidate::Kind::function;
            y.name = std::string(c.text(x->name));
            y.item = x;
            y.doc = x->doc;
            out.push_back(suggestion(c, y));
        }
    }
    return out;
}

}  // namespace calx
