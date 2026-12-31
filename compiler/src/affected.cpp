#include "affected.h"

#include <algorithm>
#include <chrono>
#include <cstdlib>
#include <filesystem>
#include <thread>
#include <unordered_set>

#include "effects.h"
#include "record.h"

namespace calx {

namespace {

constexpr std::string_view kFirstLine = "calx tests 2";
// Enough to go back and forth between a few versions of the code.
constexpr std::size_t kKeepPasses = 8;
constexpr std::size_t kKeepVersions = 8;
constexpr std::size_t kKeepTests = 20000;
constexpr std::size_t kKeepParts = 200000;
// The part that stands for everything that isn't in the program.
const std::string kSetup = "how it runs";

std::string hash_all(std::vector<std::string> all) {
    std::sort(all.begin(), all.end());
    std::vector<std::string_view> views(all.begin(), all.end());
    return hash_hex(views);
}

}  // namespace

TestRecord::TestRecord(std::string path, std::string& trouble) : path_(std::move(path)) {
    std::string text;
    if (!read_file(path_, text)) return;
    // The last line is a hash of the rest, so a part of a file is never taken for one.
    std::size_t last = text.size() < 34 ? 0 : text.size() - 34;
    bool whole = last > 0 && text[last] == '\n' && text.back() == '\n' &&
                 hash_hex({std::string_view(text).substr(0, last + 1)}) == text.substr(last + 1, 32);
    if (whole && text.compare(0, kFirstLine.size() + 1, std::string(kFirstLine) + "\n") != 0) return;  // another version's
    if (!whole) {
        trouble = "what's kept of earlier runs is damaged, so every test counts as new";
        return;
    }
    std::size_t at = kFirstLine.size() + 1;
    while (at < last) {
        std::size_t end = text.find('\n', at);
        std::string_view line = std::string_view(text).substr(at, end - at);
        at = end + 1;
        std::vector<std::string_view> words;
        for (std::size_t i = 0; i <= line.size();) {
            std::size_t tab = std::min(line.find('\t', i), line.size());
            words.push_back(line.substr(i, tab - i));
            i = tab + 1;
        }
        auto number = [](std::string_view word) { return std::strtoull(std::string(word).c_str(), nullptr, 10); };
        if (words[0] == "version" && words.size() == 2) {
            version = number(words[1]);
        } else if (words[0] == "test" && words.size() >= 4) {
            Test& t = tests[std::string(words[1])];
            t.last_passed = words[2] == "passed";
            t.version = number(words[3]);
            for (std::size_t i = 4; i < words.size(); i++) t.fingerprints.emplace_back(words[i]);
        } else if (words[0] == "part" && words.size() >= 4 && words.size() % 2 == 0) {
            auto& all = parts[std::string(words[1])];
            for (std::size_t i = 2; i + 1 < words.size(); i += 2) all.emplace_back(number(words[i]), words[i + 1]);
        }
    }
}

bool TestRecord::passed(const std::string& test, const std::string& fingerprint) const {
    auto it = tests.find(test);
    if (it == tests.end()) return false;
    const std::vector<std::string>& all = it->second.fingerprints;
    return std::find(all.begin(), all.end(), fingerprint) != all.end();
}

void TestRecord::note(const std::string& test, const std::string& fingerprint, bool passed) {
    Test& t = tests[test];
    t.last_passed = passed;
    t.version = version;
    std::erase(t.fingerprints, fingerprint);
    if (passed && !fingerprint.empty()) t.fingerprints.push_back(fingerprint);
    if (t.fingerprints.size() > kKeepPasses) t.fingerprints.erase(t.fingerprints.begin());
}

void TestRecord::take(const std::unordered_map<std::string, std::string>& now) {
    bool same = parts.size() == now.size();
    for (auto p = now.begin(); same && p != now.end(); ++p) {
        auto was = parts.find(p->first);
        same = was != parts.end() && !was->second.empty() && was->second.back().second == p->second;
    }
    if (same) return;
    version++;
    std::erase_if(parts, [&](const auto& p) { return !now.count(p.first); });
    for (const auto& [name, hash] : now) {
        auto& all = parts[name];
        if (!all.empty() && all.back().second == hash) continue;
        all.emplace_back(version, hash);
        if (all.size() > kKeepVersions) all.erase(all.begin());
    }
}

TestRecord::Was TestRecord::part_was(const Test& test, const std::string& part, const std::string& hash) const {
    auto at = parts.find(part);
    if (at == parts.end()) return Was::absent;
    const std::string* then = nullptr;
    for (const auto& [v, h] : at->second) {
        if (v <= test.version) then = &h;
    }
    if (then) return *then == hash ? Was::same : Was::changed;
    return at->second.size() < kKeepVersions ? Was::absent : Was::changed;
}

bool TestRecord::save() const {
    std::string text(kFirstLine);
    text += "\nversion\t" + std::to_string(version) + "\n";
    // Sorted, so the same results give the same file.
    std::vector<std::string> lines;
    if (tests.size() <= kKeepTests) {
        for (const auto& [name, t] : tests) {
            std::string line = "test\t" + name + (t.last_passed ? "\tpassed\t" : "\tfailed\t") + std::to_string(t.version);
            for (const std::string& f : t.fingerprints) line += "\t" + f;
            lines.push_back(std::move(line));
        }
    }
    // Without them, a plan only can't name what changed.
    if (parts.size() <= kKeepParts) {
        for (const auto& [name, all] : parts) {
            std::string line = "part\t" + name;
            for (const auto& [v, hash] : all) line += "\t" + std::to_string(v) + "\t" + hash;
            lines.push_back(std::move(line));
        }
    }
    std::sort(lines.begin(), lines.end());
    for (const std::string& line : lines) text += line + "\n";
    text += hash_hex({std::string_view(text)}) + "\n";
    std::error_code ec;
    std::string dir = std::filesystem::path(path_).parent_path().string();
    std::filesystem::create_directories(dir, ec);
    // Windows doesn't let a file be replaced while someone has it open, as another run does to read it.
    for (int tries = 0; tries < 50; tries++) {
        if (write_file_atomic(path_, text)) return true;
        if (!file_exists(path_)) return false;
        std::this_thread::sleep_for(std::chrono::milliseconds(10));
    }
    return false;
}

ForeignCode foreign_code(Target target, const Linking& linking) {
    namespace fs = std::filesystem;
    ForeignCode out;
    std::vector<std::string> parts;
    auto file = [&](const std::string& path) {
        std::string text;
        bool there = read_file(path, text);
        parts.push_back(path);
        parts.push_back(there ? hash_hex({std::string_view(text)}) : "isn't there");
        return text;
    };
    for (const ForeignSource& s : linking.sources) {
        file(s.path);
        parts.push_back(s.language);
        for (const std::string& f : s.flags) parts.push_back(f);
    }
    for (const std::string& h : linking.headers) file(h);
    for (const auto* names : {&linking.libraries, &linking.frameworks, &linking.folders, &linking.link_options}) {
        parts.push_back("of these");
        parts.insert(parts.end(), names->begin(), names->end());
    }
    // A replacement DLL can have the same size, timestamp and import library. Include the contents
    // of shared libraries in the search folders, including ones loaded through another library.
    std::vector<std::string> loaded;
    std::error_code ec;
    if (!linking.libraries.empty()) {
        for (const std::string& dir : linking.folders) {
            std::vector<std::string> here;
            for (fs::directory_iterator it(long_path(dir), ec), end; !ec && it != end; it.increment(ec)) {
                std::string name = it->path().filename().string();
                std::string suffix = name;
                if (target.os == Os::windows) {
                    for (char& c : suffix) if (c >= 'A' && c <= 'Z') c += 'a' - 'A';
                }
                if (!suffix.ends_with(".dll") && !suffix.ends_with(".dylib") && !suffix.ends_with(".so") &&
                    suffix.find(".so.") == std::string::npos) continue;
                if (it->is_regular_file(ec)) here.push_back(name);
                if (ec) break;
            }
            if (ec && out.unseen.empty()) out.unseen = dir;
            std::sort(here.begin(), here.end());
            for (const std::string& name : here) {
                std::string path = dir + "/" + name;
                std::string text;
                if (!read_file(path, text)) {
                    if (out.unseen.empty()) out.unseen = name;
                    continue;
                }
                parts.push_back(path);
                parts.push_back(hash_hex({std::string_view(text)}));
            }
            loaded.insert(loaded.end(), here.begin(), here.end());
        }
    }
    for (const std::string& lib : linked_libraries(linking)) {
        Linking one;
        one.libraries = {lib};
        one.folders = linking.folders;
        std::vector<std::string> files = library_files(target, one);
        // The system's C library is the system's, as its kernel is, unless a folder has one of its name.
        if (files.empty() && (lib == "c" || lib == "m" || lib == "pthread" || lib == "dl" || lib == "rt")) continue;
        bool seen = false;
        for (const std::string& f : files) {
            std::string text = file(f);
            // One that only says which DLL to load, or which of the system's.
            bool stub = f.size() > 4 && f.compare(f.size() - 4, 4, ".tbd") == 0;
            if (target.os == Os::windows && text.find(".dll") != std::string::npos) {
                stub = std::none_of(loaded.begin(), loaded.end(), [&](const std::string& d) { return text.find(d) != std::string::npos; });
            }
            seen = seen || !stub;
        }
        bool named = std::find(linking.libraries.begin(), linking.libraries.end(), lib) != linking.libraries.end();
        if (!seen && named && out.unseen.empty()) out.unseen = lib;
    }
    if (!linking.frameworks.empty() && out.unseen.empty()) out.unseen = linking.frameworks[0];
    std::vector<std::string_view> views(parts.begin(), parts.end());
    out.hash = hash_hex(views);
    return out;
}

std::vector<TestPlan> plan_tests(const Program& program, const Sources& sources, const Names& names,
                                 const EmitOptions& options, const std::string& given_setup, const ForeignCode& foreign,
                                 bool remembers, TestRecord& record) {
    Reach reach(program, sources, names, options);
    Effects effects(program, names, reach, false, false);
    // The runtime is another one in a program that has std.schedule.
    std::string setup = given_setup;
    for (const Module* m : program.modules) {
        if (m->name.parts.size() == 2 && names.text(m->name.parts[0]) == "std" && names.text(m->name.parts[1]) == "schedule") {
            setup = hash_hex({setup, "std.schedule"});
        }
    }
    // A C function's own hash is of its declaration, so what's behind it goes in here.
    std::unordered_map<const Item*, std::string> behind;
    auto hash_of = [&](const Item* f, const Reached& r) -> const std::string* {
        if (!effects.foreign(f)) return &r.hash;
        std::string& h = behind[f];
        if (h.empty()) h = hash_hex({r.hash, foreign.hash});
        return &h;
    };
    std::unordered_map<std::string, std::string> parts = {{kSetup, setup}};
    std::vector<TestPlan> plans;
    std::vector<std::string> unchanged;
    for (const Item* test : program.tests) {
        TestPlan plan;
        std::string name(names.text(test->name));
        // Everything it reaches, each once.
        struct Part {
            std::string key;  // its name in C, since two modules can name something the same
            const Item* item;
            const Type* type;
            const std::string* hash;
        };
        std::vector<Part> all;
        std::unordered_set<const void*> seen;
        std::unordered_set<const Type*> shown;
        std::vector<const Reached*> work;
        bool calls_c = false;
        auto add = [&](const Reached& r, std::string key, const Item* item, const Type* type = nullptr) {
            all.push_back({std::move(key), item, type, item && item->kind == ItemKind::fn ? hash_of(item, r) : &r.hash});
            work.push_back(&r);
        };
        auto add_fn = [&](const Item* f) {
            if (!seen.insert(f).second) return;
            add(reach.fn(f), std::string(f->c_name), f);
            calls_c = calls_c || effects.foreign(f);
        };
        add_fn(test);
        for (std::size_t i = 0; i < work.size(); i++) {
            const Reached* r = work[i];
            bool called = calls_c;
            for (const Item* f : r->fns) add_fn(f);
            // C can call back what the program exports to it.
            if (calls_c && !called) {
                for (const Item* f : program.fns) {
                    if (f->export_c) add_fn(f);
                }
            }
            for (const Item* c : r->consts) {
                if (seen.insert(c).second) add(reach.constant(c), std::string(c->c_name), c);
            }
            for (const Type* t : r->types) {
                if (!seen.insert(t).second) continue;
                const Reached& of_type = reach.type(t);
                add(of_type, "type " + of_type.c_name, nullptr, t);
            }
            for (const Type* t : r->shown) {
                if (!shown.insert(t).second) continue;
                const Reached& of_shown = reach.shown(t);
                add(of_shown, "shown " + of_shown.c_name, nullptr, t);
            }
        }
        bool dead;
        std::vector<EffectPath> depends = effects.of(test, false, dead);
        if (!depends.empty() || dead) {
            plan.why = "it always runs, as it can ";
            plan.why += dead ? "come to code that has no C" : effect_words(depends[0].bit);
            for (std::size_t i = 1; !dead && i < depends[0].through.size(); i++) {
                plan.why += (i == 1 ? " (`" : " > `") + effects.name(depends[0].through[i]) + "`";
                if (i + 1 == depends[0].through.size() || effects.module_of(depends[0].through[i]).rfind("std.", 0) == 0) {
                    plan.why += ")";
                    break;
                }
            }
        } else if (calls_c && !foreign.unseen.empty()) {
            plan.why = "it always runs, as it calls C, and Calx can't see whether the library `" + foreign.unseen + "` is another now";
        } else {
            std::vector<std::string> hashes = {setup};
            for (const Part& p : all) hashes.push_back(p.key + "=" + *p.hash);
            plan.fingerprint = hash_all(std::move(hashes));
            auto before = record.tests.find(name);
            if (record.passed(name, plan.fingerprint)) {
                plan.run = false;
                plan.why = "it passed with all it uses as it is now";
                unchanged.push_back(name);
            } else if (before == record.tests.end()) {
                plan.why = remembers ? "it hasn't run before" : "earlier runs don't count";
            } else if (!before->second.last_passed) {
                plan.why = "it failed the last time";
            } else {
                // What's in the program's own code first, then the standard library's and the types.
                std::string first;
                int best = 3;
                std::size_t count = 0;
                for (const Part& p : all) {
                    TestRecord::Was was = record.part_was(before->second, p.key, *p.hash);
                    if (was == TestRecord::Was::same || record.parts.empty()) continue;
                    count++;
                    std::string shown = p.item ? p.item->kind == ItemKind::fn ? effects.name(p.item) : std::string(names.text(p.item->name))
                                               : std::string(p.type->name);
                    int rank = !p.item ? 1 : effects.module_of(p.item).rfind("std.", 0) == 0 || p.item->is_closure ? 2 : 0;
                    if (rank < best) {
                        best = rank;
                        first = (p.item && p.item->is_closure ? shown : "`" + shown + "`") + (was == TestRecord::Was::absent ? " is new" : " changed");
                    }
                }
                if (count > 1) first += ", and " + std::to_string(count - 1) + " more";
                bool other = record.part_was(before->second, kSetup, setup) == TestRecord::Was::changed;
                plan.why = count   ? first
                           : other ? "the compiler, the runtime or how the tests run has changed"
                                   : "something it uses changed since it last passed";
            }
        }
        for (const Part& p : all) parts[p.key] = *p.hash;
        plans.push_back(std::move(plan));
    }
    std::unordered_set<std::string_view> there;
    for (const Item* test : program.tests) there.insert(names.text(test->name));
    std::erase_if(record.tests, [&](const auto& t) { return !there.count(t.first); });
    record.take(parts);
    // As good as run and passed, so what changes after this is the reason for the next run.
    for (const std::string& name : unchanged) {
        record.tests[name].version = record.version;
        record.tests[name].last_passed = true;
    }
    return plans;
}

}  // namespace calx
