#include "modules.h"
#include "jobs.h"
#include "toolchain.h"

#include <algorithm>
#include <atomic>
#include <cctype>
#include <filesystem>
#include <memory>
#include <string>
#include <thread>
#include <unordered_map>
#include <unordered_set>

namespace calx {

namespace fs = std::filesystem;

namespace {

std::string q(std::string_view s) { return "`" + std::string(s) + "`"; }

// `std.core`: the interfaces behind the derived properties, which a struct or an enum implements to
// write its own (D102). Every program has it, and nothing imports it: the checker finds these
// names here when a module doesn't declare them, and they're reserved, so none can.
//
// `Error` is here too, the error any error converts into (CLX-95): a module sees it unless it
// declares or imports an `Error` of its own, as `std.zlib` does. `try` converts with
// `error_from`, and `.context(...)` with `error_context` or `error_add_context`, which no module
// can name. Only the functions a program uses are compiled into it.
const char* const kCore = R"(module std.core

pub interface Equal {
    fn eq(self, other: Self) -> bool
}

pub interface Display {
    fn show(self)
}

pub interface Hash {
    fn hash(self, h: mut Hasher)
}

pub interface Order {
    fn cmp(self, other: Self) -> Ordering
}

pub struct Hasher {
    state: u64
}

pub interface From<T> {
    fn from(value: own T) -> Self
}

pub interface JavaHash {
    fn java_hash(self) -> i32
}

pub interface Iterator<T> {
    fn next(mut self) -> T?
}

pub interface Add<T> {
    fn add(self, other: T) -> Self
}

pub interface Sub<T> {
    fn sub(self, other: T) -> Self
}

pub interface Mul<T> {
    fn mul(self, other: T) -> Self
}

pub interface Div<T> {
    fn div(self, other: T) -> Self
}

pub interface Rem<T> {
    fn rem(self, other: T) -> Self
}

pub interface Neg {
    fn neg(self) -> Self
}

pub interface Index<K> {
    type Value

    fn index(self, key: K) -> Self.Value
}

pub interface SetIndex<K, V> {
    fn set_index(mut self, key: K, value: own V)
}

pub struct Error {
    text: String
    doing: List<String>
}

impl Error {
    pub fn new(message: own String) -> Error {
        return Error { text: message, doing: List<String>() }
    }

    pub fn message(self) -> String {
        return self.text.copy()
    }

    pub fn contexts(self) -> List<String> {
        var out = List<String>()
        out.reserve(self.doing.len())
        var i = self.doing.len()
        while i > 0 {
            i -= 1
            out.push(self.doing[i].copy())
        }
        return out
    }

    pub fn with_context(own self, text: own String) -> Error {
        var e = self
        e.doing.push(text)
        return e
    }
}

impl Display for Error {
    fn show(self) {
        var i = self.doing.len()
        while i > 0 {
            i -= 1
            print("{self.doing[i]}: ")
        }
        print(self.text)
    }
}

pub fn error_from<T: Display>(value: own T) -> Error {
    return Error { text: "{value}", doing: List<String>() }
}

pub fn error_context<T: Display>(value: own T, text: own String) -> Error {
    var doing = List<String>()
    doing.push(text)
    return Error { text: "{value}", doing: doing }
}

pub fn error_add_context(value: own Error, text: own String) -> Error {
    return value.with_context(text)
}
/// The place a `@track_caller` function was called from, as `caller()` gives it inside one.
pub struct Caller {
    /// The source file's path, as the program was built from it: `src/main.calx`.
    pub file: String
    pub line: u32
    pub column: u32
    /// The name of the function the call is in, such as `main`, or `<closure>` in a closure.
    pub function: String
}

impl Display for Caller {
    fn show(self) {
        print("{self.file}:{self.line}:{self.column}")
    }
}

// A `@track_caller` function's hidden parameter, `path:line:column`, a zero byte, then the
// function's name. The path can hold colons, as `C:/a.calx` does, so the numbers are the last two.
pub fn caller_from(text: str) -> Caller {
    var nul: usize = 0
    while text.byte_at(nul) != 0 {
        nul += 1
    }
    var at = nul
    var column: u32 = 0
    var scale: u32 = 1
    while text.byte_at(at - 1) != 58 {
        at -= 1
        column += u32(text.byte_at(at) - 48) * scale
        scale *= 10
    }
    at -= 1
    var line: u32 = 0
    scale = 1
    while text.byte_at(at - 1) != 58 {
        at -= 1
        line += u32(text.byte_at(at) - 48) * scale
        scale *= 10
    }
    return Caller { file: String(text[0..at - 1]), line: line, column: column, function: String(text[nul + 1..text.len()]) }
}
)";

}  // namespace

class Loader {
public:
    Loader(ParseContext ctx, Sources& sources, const std::string& home, const std::string& home_error)
        : ctx_(ctx), sources_(sources), home_(home), home_error_(home_error) {}

    std::vector<Module*> run(std::uint32_t main_file) {
        Module* core = parse_file(ctx_, sources_.add("<std.core>", kCore));
        core->builtin = true;
        order_.push_back(core);
        Module* m = parse_file(ctx_, main_file);
        fs::path path(sources_.file(main_file).path);
        std::string stem = path.stem().string();
        fs::path dir = path.parent_path();
        if (m->name.parts.empty()) {
            // Without a `module` line, the main module is named after its file. One that isn't a
            // name, such as `2d-test.calx`, is still a program; it just can't be imported.
            std::string name;
            for (char c : stem) name += std::isalnum(static_cast<unsigned char>(c)) ? c : '_';
            if (name.empty() || std::isdigit(static_cast<unsigned char>(name[0]))) name = "m" + name;
            std::vector<Name> parts{ctx_.names.intern(name)};
            m->name.parts = ctx_.arena.copy(parts);
        } else {
            // `module a.b.c` is `a/b/c.calx`, so the root is two folders up.
            const Slice<Name>& parts = m->name.parts;
            std::string_view last = text(parts[parts.size() - 1]);
            if (last != stem) {
                ctx_.diags.error(m->name.span, "module " + q(dotted(parts)) + " must be in a file named " +
                                                   q(std::string(last) + ".calx"));
            }
            for (std::size_t i = parts.size() - 1; i-- > 0;) {
                if (dir.filename().string() != text(parts[i])) {
                    ctx_.diags.error(m->name.span, "module " + q(dotted(parts)) + " must be in the folder " +
                                                       q(folder_of(parts)) + " under the source root");
                    break;
                }
                dir = dir.parent_path();
            }
        }
        root_ = dir;
        // `std` is the standard library's, so a program's own modules can't use the name.
        if (!m->name.parts.empty() && text(m->name.parts[0]) == "std" && !in_std(path)) {
            ctx_.diags.error(m->name.span.end > m->name.span.begin ? m->name.span : Span{main_file, 0, 0},
                             "`std` is the standard library's name, so a program's modules can't use it");
        }
        by_name_[dotted(m->name.parts)] = m;
        main_ = m;
        if (package_options_.enabled && !in_std(path)) {
            // The calx.toml nearest the main file, and the packages it depends on (CLX-370).
            packages_from_ = package_options_.from.empty() ? path.parent_path().generic_string() : package_options_.from;
            std::size_t errors = ctx_.diags.error_count();
            load_packages(sources_, ctx_.diags, packages_from_, packages_, package_options_.sealing);
            if (ctx_.diags.error_count() != errors) return order_;
            if (packages_.any()) {
                std::string first(text(m->name.parts[0]));
                if (packages_.find(first) > 0) {
                    ctx_.diags.error(m->name.span.end > m->name.span.begin ? m->name.span : Span{main_file, 0, 0},
                                     q(first) + " is the name of a package this program uses, so this package's modules can't use it");
                }
            }
        }
        if (package_options_.sealing.on && !seal(m, path)) return order_;
        preload(m);
        visit(m);
        return order_;
    }

    void use_packages(const PackageOptions& options) { package_options_ = options; }
    const PackageSet& packages() const { return packages_; }
    std::string packages_from() const { return packages_from_; }

    void add_items(Module* m, const std::vector<Item*>& items) {
        std::vector<Item*> all(m->items.begin(), m->items.end());
        all.insert(all.end(), items.begin(), items.end());
        m->items = ctx_.arena.copy(all);
        // Put every module in order again, from the main one. Their imports are found already,
        // and new ones are found as the walk meets them.
        Module* core = order_.front();
        order_.clear();
        state_.clear();
        stack_.clear();
        order_.push_back(core);
        preload(main_);
        visit(main_);
    }

    const std::vector<Module*>& modules() const { return order_; }
    std::string root() const { return root_.generic_string(); }

    std::vector<std::string> folders() const {
        std::vector<std::string> out;
        for (const auto& [dir, names] : listings_) out.push_back(dir);
        return out;
    }

private:
    // CLX-968: works out the folders a sealed build reads modules from: std's, the packages' the
    // command trusts, those of the packages the program uses, and without a calx.toml the main
    // file's. The main file `m`, at `path`, is in one too, and so is the folder its `module` line makes the
    // root, or a line naming enough folders could make that any folder above it.
    bool seal(Module* m, const fs::path& path) {
        if (!home_.empty()) places_.push_back({real_folder((fs::path(home_) / "std").string()), true});
        for (const std::string& t : package_options_.sealing.trusted) places_.push_back({t, true});
        std::string own = real_folder(packages_.any() ? packages_.packages[0].dir : path.parent_path().string());
        auto add = [&](const std::string& dir) {
            for (const Place& p : places_) if (p.dir == dir) return;
            places_.push_back({dir, false});
        };
        add(own);
        for (const Package& p : packages_.packages) add(real_folder(p.dir));
        if (!real_within(real_folder(root_.string()), own)) {
            ctx_.diags.error(m->name.span, "this `module` line makes the source root a folder above the package's, which a `--sealed` "
                                           "build doesn't read; put a calx.toml in the root");
            return false;
        }
        if (!place(path, m->untrusted)) {
            ctx_.diags.error(Span{m->file, 0, 0}, "this file is a link to one outside its package, which a `--sealed` build doesn't read");
            return false;
        }
        return true;
    }

    // Whether a sealed build reads the file at `path`, and whether it's `untrusted`: the innermost of
    // the folders it's in says, as a package can be in another's folder.
    bool place(const fs::path& path, bool& untrusted) const {
        std::string file = real_folder(path.string());
        const Place* in = nullptr;
        for (const Place& p : places_) {
            if (real_within(file, p.dir) && (!in || p.dir.size() > in->dir.size())) in = &p;
        }
        untrusted = !in || !in->trusted;
        return in != nullptr;
    }

    bool sealed_out(const fs::path& path) const {
        bool untrusted = false;
        return package_options_.sealing.on && !place(path, untrusted);
    }

    std::string_view text(Name n) const { return ctx_.names.text(n); }

    std::string dotted(const Slice<Name>& parts) const {
        std::string s;
        for (std::size_t i = 0; i < parts.size(); i++) {
            if (i) s += '.';
            s += text(parts[i]);
        }
        return s;
    }

    std::string folder_of(const Slice<Name>& parts) const {
        std::string s;
        for (std::size_t i = 0; i + 1 < parts.size(); i++) {
            if (i) s += '/';
            s += text(parts[i]);
        }
        return s;
    }

    // Depth first, so each module comes after the ones it imports, and a module met again while
    // it's still being visited closes a cycle.
    void visit(Module* m) {
        state_[m] = 1;
        stack_.push_back(m);
        for (Item* it : m->items) {
            if (it->kind != ItemKind::import) continue;
            Module* target = it->imported ? it->imported : find(it, m);
            if (!target) continue;
            it->imported = target;
            int st = state_[target];
            if (st == 1) {
                cycle(it, target);
                it->imported = nullptr;
            } else if (st == 0) {
                visit(target);
            }
        }
        stack_.pop_back();
        select_targets(ctx_, m);
        state_[m] = 2;
        order_.push_back(m);
    }

    void cycle(Item* imp, Module* target) {
        if (target == stack_.back()) {
            ctx_.diags.error(imp->import_path.span, q(dotted(target->name.parts)) + " imports itself");
            return;
        }
        std::size_t k = 0;
        while (stack_[k] != target) k++;
        std::string chain = q(dotted(stack_[k]->name.parts));
        for (std::size_t i = k + 1; i < stack_.size(); i++) {
            chain += (i == k + 1 ? " imports " : ", which imports ") + q(dotted(stack_[i]->name.parts));
        }
        chain += ", which imports " + q(dotted(target->name.parts));
        ctx_.diags.error(imp->import_path.span, "imports can't form a cycle: " + chain);
    }

    std::string dotted(const std::vector<Name>& parts) const {
        std::string s;
        for (std::size_t i = 0; i < parts.size(); i++) {
            if (i) s += '.';
            s += text(parts[i]);
        }
        return s;
    }

    // The package a module is in: 0 for the main one, or for a program with no calx.toml.
    std::size_t package_of(Module* m) const {
        auto it = package_of_.find(m);
        return it == package_of_.end() ? 0 : it->second;
    }

    // Where package `p`'s module names start from.
    fs::path base_of(std::size_t p) const { return p == 0 ? root_ : fs::path(packages_.packages[p].dir); }

    // A module's whole name, which no other module of the program has: its name in its package,
    // after the package's name, but for a package's module of its own name, which is the
    // package's. The main package's modules have their names as they are.
    std::string whole_name(std::size_t p, const std::vector<Name>& rel) const {
        if (p == 0) return dotted(rel);
        const std::string& pkg = packages_.packages[p].name;
        if (rel.size() == 1 && text(rel[0]) == pkg) return pkg;
        return pkg + "." + dotted(rel);
    }

    // Fast lexical pre-scan for `import a.b.c` lines in raw source text (~3 us per file), so
    // `preload` discovers the entire transitive import graph (including long linear import chains
    // like `m63 -> m62 -> ... -> m0`) without waiting for full parsing between waves, then parses
    // every module in a single parallel pass across all cores.
    static std::vector<std::vector<std::string_view>> scan_imports_fast(std::string_view src) {
        std::vector<std::vector<std::string_view>> out;
        std::size_t i = 0, n = src.size();
        if (n >= 3 && static_cast<unsigned char>(src[0]) == 0xEF && static_cast<unsigned char>(src[1]) == 0xBB &&
            static_cast<unsigned char>(src[2]) == 0xBF) {
            i = 3;
        }
        auto is_id = [](unsigned char c) { return std::isalnum(c) || c == '_'; };
        while (i < n) {
            std::size_t line_start = i;
            const void* nl = std::memchr(src.data() + i, '\n', n - i);
            std::size_t line_end = nl ? static_cast<std::size_t>(static_cast<const char*>(nl) - src.data()) : n;
            i = nl ? line_end + 1 : n;
            std::size_t p = line_start;
            while (p < line_end && (src[p] == ' ' || src[p] == '\t' || src[p] == '\r')) p++;
            if (p + 7 > line_end || src.compare(p, 6, "import") != 0 || (src[p + 6] != ' ' && src[p + 6] != '\t')) continue;
            p += 6;
            while (p < line_end && (src[p] == ' ' || src[p] == '\t')) p++;
            std::vector<std::string_view> parts;
            while (p < line_end) {
                if (src[p] == '{') break;
                std::size_t s = p;
                while (p < line_end && is_id(static_cast<unsigned char>(src[p]))) p++;
                if (p == s) break;
                parts.push_back(src.substr(s, p - s));
                if (p < line_end && src[p] == '.') {
                    p++;
                    continue;
                }
                break;
            }
            if (!parts.empty()) out.push_back(std::move(parts));
        }
        return out;
    }

    // Two-phase parallel preloader:
    //   1) Fast BFS file read + lightweight import scan discovers the entire reachable graph
    //      without parsing between waves (handles both wide DAGs and deep chains).
    //   2) Lex + parse every discovered module in one parallel batch (largest first) into
    //      per-file arenas, then hand off to `find` so DFS order and diagnostics stay identical.
    void preload(Module* root) {
        struct LoadJob {
            std::string name;
            std::string file_path;
            std::size_t pkg = 0;
            std::uint32_t file_id = 0;
            std::unique_ptr<SourceFile> sf;
            Module* mod = nullptr;
            std::vector<SkippedBody> later;
            std::unique_ptr<Arena> arena;
            std::unique_ptr<Diagnostics> diags;
        };
        std::unordered_set<std::string> queued;
        std::vector<LoadJob> all_jobs;
        unsigned max_threads = job_count();

        auto enqueue_import = [&](std::size_t pkg, const std::vector<Name>& parts_in, std::vector<LoadJob>& batch) {
            if (parts_in.empty()) return;
            std::string written = dotted(parts_in);
            bool is_std = text(parts_in[0]) == "std";
            std::string first(text(parts_in[0]));
            std::size_t target = pkg;
            std::vector<Name> rel = parts_in;
            if (!is_std && packages_.any()) {
                const Package& here = packages_.packages[pkg];
                int dep = -1;
                if (auto d = here.deps.find(first); d != here.deps.end()) dep = static_cast<int>(d->second);
                else if (package_options_.any && pkg == 0) dep = packages_.find(first);
                if (dep > 0) {
                    if (local(pkg, parts_in[0])) return;
                    target = static_cast<std::size_t>(dep);
                    rel.erase(rel.begin());
                    if (rel.empty()) rel.push_back(parts_in[0]);
                }
            }
            std::string name = is_std ? written : whole_name(target, rel);
            if (by_name_.count(name) || preloaded_.count(name)) return;
            if (is_std && home_.empty()) return;
            fs::path base = is_std ? fs::path(home_) : base_of(target);
            if (!exact_case(base, rel)) return;
            if (!queued.insert(name).second) return;
            fs::path file = base;
            for (Name p : rel) file /= std::string(text(p));
            file += ".calx";
            if (sealed_out(file)) return;  // `find` says why
            LoadJob job;
            job.name = std::move(name);
            job.file_path = file.generic_string();
            job.pkg = is_std ? 0 : target;
            batch.push_back(std::move(job));
        };

        // Seed wave from root (and any already-linked modules).
        std::vector<LoadJob> wave;
        {
            std::vector<std::pair<Module*, std::size_t>> mods = {{root, package_of(root)}};
            std::unordered_set<Module*> scanned = {root};
            for (std::size_t fi = 0; fi < mods.size(); fi++) {
                Module* from = mods[fi].first;
                std::size_t pkg = mods[fi].second;
                for (Item* imp : from->items) {
                    if (imp->kind != ItemKind::import) continue;
                    if (imp->imported) {
                        if (scanned.insert(imp->imported).second) mods.push_back({imp->imported, package_of(imp->imported)});
                        continue;
                    }
                    std::vector<Name> parts(imp->import_path.parts.begin(), imp->import_path.parts.end());
                    enqueue_import(pkg, parts, wave);
                }
            }
        }

        // Phase 1: discover & read all reachable files with zero parsing overhead between waves.
        while (!wave.empty()) {
            unsigned io_threads = wave.size() >= 4 ? std::min<unsigned>(static_cast<unsigned>(wave.size()), max_threads) : 1;
            if (io_threads <= 1) {
                for (LoadJob& j : wave) {
                    std::string buf;
                    if (sources_.read(j.file_path, buf)) j.sf = std::make_unique<SourceFile>(j.file_path, std::move(buf));
                }
            } else {
                std::atomic<std::size_t> next{0};
                std::vector<std::thread> workers;
                workers.reserve(io_threads);
                for (unsigned t = 0; t < io_threads; t++) {
                    workers.emplace_back([&] {
                        for (;;) {
                            std::size_t i = next.fetch_add(1, std::memory_order_relaxed);
                            if (i >= wave.size()) break;
                            std::string buf;
                            if (sources_.read(wave[i].file_path, buf)) {
                                wave[i].sf = std::make_unique<SourceFile>(wave[i].file_path, std::move(buf));
                            }
                        }
                    });
                }
                for (auto& w : workers) w.join();
            }

            std::vector<LoadJob> next_wave;
            for (LoadJob& j : wave) {
                if (!j.sf) continue;
                auto imps = scan_imports_fast(j.sf->text);
                j.file_id = sources_.adopt_loaded(std::move(j.sf));
                std::size_t pkg = j.pkg;
                all_jobs.push_back(std::move(j));
                for (const auto& imp_parts : imps) {
                    std::vector<Name> names_vec;
                    names_vec.reserve(imp_parts.size());
                    for (std::string_view sv : imp_parts) names_vec.push_back(ctx_.names.intern(sv));
                    enqueue_import(pkg, names_vec, next_wave);
                }
            }
            wave = std::move(next_wave);
        }
        if (all_jobs.empty()) return;

        // Phase 2: lex and parse EVERY discovered file in ONE parallel pass (largest first).
        std::vector<std::size_t> order(all_jobs.size());
        for (std::size_t i = 0; i < order.size(); i++) order[i] = i;
        std::sort(order.begin(), order.end(), [&](std::size_t a, std::size_t b) {
            return sources_.file(all_jobs[a].file_id).text.size() > sources_.file(all_jobs[b].file_id).text.size();
        });
        unsigned pthreads = order.size() >= 4 ? std::min<unsigned>(static_cast<unsigned>(order.size()), max_threads) : 1;
        if (pthreads <= 1) {
            for (std::size_t idx : order) {
                LoadJob& j = all_jobs[idx];
                j.arena = std::make_unique<Arena>();
                j.diags = std::make_unique<Diagnostics>(sources_);
                j.mod = parse_file(ParseContext{sources_, ctx_.names, *j.arena, *j.diags, nullptr, ctx_.wasm32}, j.file_id);
            }
        } else {
            ctx_.names.set_parallel(true);
            std::atomic<std::size_t> next{0};
            std::vector<std::thread> workers;
            workers.reserve(pthreads);
            for (unsigned t = 0; t < pthreads; t++) {
                workers.emplace_back([&] {
                    for (;;) {
                        std::size_t k = next.fetch_add(1, std::memory_order_relaxed);
                        if (k >= order.size()) break;
                        LoadJob& j = all_jobs[order[k]];
                        j.arena = std::make_unique<Arena>();
                        j.diags = std::make_unique<Diagnostics>(sources_);
                        j.mod = parse_file(ParseContext{sources_, ctx_.names, *j.arena, *j.diags, nullptr, ctx_.wasm32}, j.file_id, &j.later);
                    }
                });
            }
            for (auto& w : workers) w.join();
            ctx_.names.set_parallel(false);
            std::vector<DeferredFile> large;
            for (std::size_t idx : order) {
                LoadJob& j = all_jobs[idx];
                if (j.later.empty()) continue;
                large.push_back({ParseContext{sources_, ctx_.names, *j.arena, *j.diags, nullptr, ctx_.wasm32}, j.file_id, std::move(j.later)});
            }
            parse_deferred_bodies(large);
        }
        for (LoadJob& j : all_jobs) {
            if (!j.mod) continue;
            ctx_.arena.adopt(std::move(*j.arena));
            preloaded_.emplace(j.name, Preloaded{j.file_id, j.mod, std::move(j.diags)});
        }
    }

    Module* find(Item* imp, Module* from) {
        const Slice<Name>& parts = imp->import_path.parts;
        std::string written = dotted(parts);
        bool is_std = text(parts[0]) == "std";
        std::string first(text(parts[0]));
        std::size_t pkg = package_of(from);
        std::size_t target = pkg;
        std::vector<Name> rel(parts.begin(), parts.end());
        // `import spar.window` in a package whose calx.toml lists `spar` is spar's `window`.
        if (!is_std && packages_.any()) {
            const Package& here = packages_.packages[pkg];
            int dep = -1;
            if (auto d = here.deps.find(first); d != here.deps.end()) dep = static_cast<int>(d->second);
            else if (package_options_.any && pkg == 0) dep = packages_.find(first);
            if (dep > 0) {
                if (local(pkg, parts[0])) {
                    ctx_.diags.error(imp->import_path.span, q(first) + " is both a package " + where_listed(pkg) +
                                                                " and a module of " + this_package(pkg) + "; rename the module");
                    return nullptr;
                }
                target = static_cast<std::size_t>(dep);
                rel.erase(rel.begin());
                if (rel.empty()) rel.push_back(parts[0]);
            }
        }
        std::string name = is_std ? written : whole_name(target, rel);
        if (auto it = by_name_.find(name); it != by_name_.end()) return it->second;
        if (is_std && home_.empty()) {
            ctx_.diags.error(imp->import_path.span, "can't import " + q(name) + ": " + home_error_);
            by_name_[name] = nullptr;
            return nullptr;
        }
        fs::path base = is_std ? fs::path(home_) : base_of(target);
        fs::path file = base;
        for (Name p : rel) file /= std::string(text(p));
        file += ".calx";
        std::uint32_t id = 0;
        Module* m = nullptr;
        if (auto pit = preloaded_.find(name); pit != preloaded_.end()) {
            id = pit->second.id;
            m = pit->second.mod;
            if (pit->second.diags) ctx_.diags.adopt(std::move(*pit->second.diags));
            preloaded_.erase(pit);
        } else {
            bool there = exact_case(base, rel);
            if (there && sealed_out(file)) {
                ctx_.diags.error(imp->import_path.span, q(name) + " is a link to a file outside the packages this program uses, which a "
                                                                  "`--sealed` build doesn't read");
                by_name_[name] = nullptr;
                return nullptr;
            }
            id = there ? sources_.load(file.generic_string()) : 0;
        }
        if (id == 0 && is_std) {
            ctx_.diags.error(imp->import_path.span, "the standard library has no module " + q(name));
            by_name_[name] = nullptr;
            return nullptr;
        }
        if (id == 0) {
            const std::string& pname = packages_.any() ? packages_.packages[target].name : std::string();
            if (target != pkg && rel.size() == 1 && text(rel[0]) == pname) {
                ctx_.diags.error(imp->import_path.span, "the package " + q(pname) + " has no module of its own name, the file " +
                                                            q(file.generic_string()) + "; import one of its modules, as " +
                                                            q("import " + pname + ".NAME"));
            } else if (target != pkg) {
                ctx_.diags.error(imp->import_path.span, "the package " + q(pname) + " has no module " + q(dotted(rel)) +
                                                            "; it would be the file " + q(file.generic_string()));
            } else if (int other = packages_.any() ? packages_.find(first) : -1; other > 0 && static_cast<std::size_t>(other) != pkg) {
                ctx_.diags.error(imp->import_path.span, q(first) + " is a package this program uses, but " +
                                                            (pkg == 0 ? std::string("this package's") : q(packages_.packages[pkg].name) + "'s") +
                                                            " calx.toml doesn't list it; add it under [dependencies] to import it here");
            } else {
                ctx_.diags.error(imp->import_path.span, "there's no module " + q(written) + "; it would be the file " +
                                                            q(file.generic_string()));
            }
            by_name_[name] = nullptr;
            return nullptr;
        }
        if (!m) m = parse_file(ctx_, id);
        if (package_options_.sealing.on) place(file, m->untrusted);
        std::string in_package = target == 0 ? "" : " of the package " + q(packages_.packages[target].name);
        std::string rel_name = dotted(rel);
        // A module in a folder says so, so that any file can be checked by itself, as editors
        // do, and still find the root.
        if (m->name.parts.empty() && rel.size() > 1) {
            Span at{id, 0, 0};
            if (!m->items.empty()) at = m->items[0]->name_span.end > m->items[0]->name_span.begin ? m->items[0]->name_span : m->items[0]->span;
            ctx_.diags.error(at, "a module in a folder starts with its `module` line: " + q("module " + rel_name));
        }
        if (!m->name.parts.empty() && dotted(m->name.parts) != rel_name) {
            ctx_.diags.error(m->name.span, "this file is module " + q(rel_name) + in_package + " by its place, so its `module` line must say " +
                                               q("module " + rel_name) + ", or be left out");
        }
        // The main package's own module can't have a name a package of the program has, which
        // would be two modules of one name.
        if (target == 0 && !is_std && packages_.any() && packages_.find(first) > 0) {
            ctx_.diags.error(imp->import_path.span, q(first) + " is the name of a package this program uses, so this package's modules can't use it; rename the module");
        }
        if (is_std || target == 0) {
            m->name.parts = parts;
        } else {
            std::vector<Name> whole;
            whole.push_back(ctx_.names.intern(packages_.packages[target].name));
            if (!(rel.size() == 1 && text(rel[0]) == packages_.packages[target].name)) whole.insert(whole.end(), rel.begin(), rel.end());
            m->name.parts = ctx_.arena.copy(whole);
        }
        package_of_[m] = is_std ? 0 : target;
        by_name_[name] = m;
        return m;
    }

    // Whether package `p` has a module or a folder of modules named `n`.
    bool local(std::size_t p, Name n) const {
        std::vector<Name> one{n};
        if (exact_case(base_of(p), one)) return true;
        fs::path dir = base_of(p);
        auto it = listings_.find((dir.empty() ? fs::path(".") : dir).string());
        std::error_code ec;
        return it != listings_.end() && it->second.count(std::string(text(n))) &&
               fs::is_directory(long_path(((dir.empty() ? fs::path(".") : dir) / std::string(text(n))).string()), ec);
    }

    std::string this_package(std::size_t p) const { return p == 0 ? "this package" : "the package " + q(packages_.packages[p].name); }

    std::string where_listed(std::size_t p) const {
        return p == 0 ? "this package's calx.toml lists" : q(packages_.packages[p].name) + "'s calx.toml lists";
    }

    // Whether the folders and file a module names exist with exactly those letters, so `import
    // Util` finds `util.calx` on neither Windows nor Linux.
    // Each folder is listed once in a build, where listing std's for each import took a program
    // that uses std.regex a millisecond (CLX-240).
    bool exact_case(const fs::path& base, const std::vector<Name>& parts) const {
        fs::path dir = base.empty() ? fs::path(".") : base;
        for (std::size_t i = 0; i < parts.size(); i++) {
            std::string want = std::string(text(parts[i])) + (i + 1 == parts.size() ? ".calx" : "");
            auto [listing, fresh] = listings_.try_emplace(dir.string());
            if (fresh) {
                std::error_code ec;
                for (fs::directory_iterator d(long_path(dir.string()), ec), end; !ec && d != end; d.increment(ec)) {
                    listing->second.insert(d->path().filename().string());
                }
            }
            if (!listing->second.count(want)) return false;
            dir /= want;
        }
        return true;
    }

    // Whether `file` is in the standard library's folder.
    bool in_std(const fs::path& file) const {
        if (home_.empty()) return false;
        std::error_code ec;
        fs::path std_dir = fs::weakly_canonical(fs::path(home_) / "std", ec);
        fs::path f = fs::weakly_canonical(file, ec);
        auto [a, b] = std::mismatch(std_dir.begin(), std_dir.end(), f.begin(), f.end());
        return a == std_dir.end();
    }

    // A folder a sealed build reads, as `real_folder` gives it, and whether its code is trusted.
    struct Place {
        std::string dir;
        bool trusted;
    };

    ParseContext ctx_;
    Sources& sources_;
    std::string home_, home_error_;
    fs::path root_;
    std::vector<Place> places_;
    struct Preloaded {
        std::uint32_t id = 0;
        Module* mod = nullptr;
        std::unique_ptr<Diagnostics> diags;
    };
    std::unordered_map<std::string, Module*> by_name_;
    std::unordered_map<std::string, Preloaded> preloaded_;
    mutable std::unordered_map<std::string, std::unordered_set<std::string>> listings_;  // each folder's names
    std::unordered_map<Module*, int> state_;  // 1 while visiting, 2 once done
    std::vector<Module*> stack_;
    std::vector<Module*> order_;
    Module* main_ = nullptr;
    PackageOptions package_options_;
    PackageSet packages_;
    std::string packages_from_;
    std::unordered_map<Module*, std::size_t> package_of_;
};

void select_targets(ParseContext ctx, Module* m) {
    if (!m->has_target) return;
    // Only an imported attribute can shadow @target, not a value with the same local name.
    for (const Item* imp : m->items) {
        if (!imp->imported) continue;
        for (const ImportName& n : imp->import_names) {
            if (ctx.names.text(n.alias ? n.alias : n.name) != "target") continue;
            for (const Item* fn : imp->imported->items) {
                if (fn->kind != ItemKind::fn || fn->name != n.name) continue;
                for (const Attribute& a : fn->attributes) {
                    if (a.name.parts.size() == 1 && ctx.names.text(a.name.parts[0]) == "attribute") return;
                }
            }
        }
    }
    std::size_t count = 0;
    for (Item* it : m->items) {
        bool seen = false, active = true;
        auto& attrs = it->attributes;
        std::size_t kept = 0;
        for (const Attribute& a : attrs) {
            if (a.name.parts.size() != 1 || ctx.names.text(a.name.parts[0]) != "target") {
                attrs[kept++] = a;
                continue;
            }
            if (it->kind != ItemKind::fn) {
                ctx.diags.error(a.span, "`@target` goes on a top-level function, including an `extern \"C\" fn`");
                continue;
            }
            if (seen) {
                ctx.diags.error(a.span, "`@target` is already set on this function");
                continue;
            }
            seen = true;
            const Expr* e = a.args.size() == 1 && !a.args[0].name ? a.args[0].value : nullptr;
            if (!e || e->kind != ExprKind::string_lit || !e->parts->interpolations.empty() || e->literal->parts.size() != 1 ||
                (e->literal->parts[0].text != "native" && e->literal->parts[0].text != "wasm32")) {
                ctx.diags.error(a.span, "use `@target(\"native\")` or `@target(\"wasm32\")`");
                continue;
            }
            active = (e->literal->parts[0].text == "wasm32") == ctx.wasm32;
        }
        attrs.count = kept;
        if (active) m->items[count++] = it;
    }
    m->items.count = count;
}

ModuleLoader::ModuleLoader(ParseContext ctx, Sources& sources, const std::string& home, const std::string& home_error)
    : impl_(std::make_unique<Loader>(ctx, sources, home, home_error)) {}

ModuleLoader::~ModuleLoader() = default;

const std::vector<Module*>& ModuleLoader::load(std::uint32_t main_file) {
    impl_->run(main_file);
    return impl_->modules();
}

void ModuleLoader::add_items(Module* m, const std::vector<Item*>& items) { impl_->add_items(m, items); }

const std::vector<Module*>& ModuleLoader::modules() const { return impl_->modules(); }

std::string ModuleLoader::root() const { return impl_->root(); }

std::vector<std::string> ModuleLoader::folders() const { return impl_->folders(); }

void ModuleLoader::use_packages(const PackageOptions& options) { impl_->use_packages(options); }

const PackageSet& ModuleLoader::packages() const { return impl_->packages(); }

std::string ModuleLoader::packages_from() const { return impl_->packages_from(); }

std::string_view core_module_source() { return kCore; }

std::vector<Module*> load_program(ParseContext ctx, Sources& sources, std::uint32_t main_file, const std::string& home,
                                  const std::string& home_error, const PackageOptions& packages) {
    Loader loader(ctx, sources, home, home_error);
    loader.use_packages(packages);
    return loader.run(main_file);
}

}  // namespace calx
